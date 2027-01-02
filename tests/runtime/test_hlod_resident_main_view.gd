extends SceneTree

# Target-backed replacement for the positive C++ dummy-SceneTree case. All
# resources and framebuffers are owned by the normal native RD compositor.
const GsRuntimeReport := preload("gs_runtime_report.gd")
const SCENARIO := "Resident HLOD Main View"
const TIMEOUT_MSEC := 10_000
const CPU_ROUTE := "INSTANCE.CULL.HLOD_CPU"
const CPU_REASON := "hlod_cpu_view_admission_selection_upload"
const SAMPLE_KEYS := [
	"frame_count", "hlod_active", "hlod_reason", "hlod_selected_nodes",
	"hlod_selected_splats", "hlod_selected_parents", "hlod_source_generation",
	"hlod_content_generation", "hlod_view_epoch", "hlod_bound_source_generation",
	"hlod_bound_relative", "hlod_bound_atlas_valid", "hlod_relative_atlas_valid",
	"hlod_bound_atlas_rid", "hlod_relative_atlas_rid",
	"hlod_relative_world_submission_active",
	"renderer_device_object_id", "stage_metrics_valid", "stage_cull_route_uid",
	"cull_route_uid", "cull_route_reason", "hlod_cpu_cut_usec", "hlod_cpu_prepare_usec",
	"hlod_cpu_prepare_timing_scope", "stage_cull_time_ms", "culling_time_ms",
	"sort_route_uid", "stage_sort_sorted_count", "sorted_splats",
	"stage_cull_status", "stage_sort_status", "stage_raster_status", "stage_composite_status",
]

var _report := GsRuntimeReport.new(SCENARIO)
var _scene: Node3D
var _node: GaussianSplatWorld3D
var _renderer: GaussianSplatRenderer
var _metrics: Dictionary = {"hlod_main_view_proof_status": "not_started", "samples": [], "orthographic_samples": []}
var _last_publication_engine_frame := -1
var _world_paths: Array[String] = []

signal publication_observed(observation: Dictionary)


func _init() -> void:
	call_deferred("_run")


func _emit_metrics() -> void:
	# Full precision preserves the measured float32 stage times through JSON.
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics, "", false, true)])


func _cleanup() -> void:
	_renderer = null
	_node = null
	if _scene != null:
		_scene.queue_free()
	_scene = null


# A file name for a paged world of this run; _finalize() removes the file. The pictures have fixed names: they stay for
# a look at them, and the next run replaces them.
func _world_path(name: String) -> String:
	_world_paths.append("user://%s_%d_%d.gsplatworld" % [name, OS.get_process_id(), Time.get_ticks_usec()])
	return _world_paths[-1]


# Runs after a pass and after a failure, when the scene and its renderers are gone and no world file is open any more.
func _finalize() -> void:
	for path in _world_paths:
		if FileAccess.file_exists(path) and DirAccess.remove_absolute(ProjectSettings.globalize_path(path)) != OK:
			push_warning("A world file of this run could not be removed: %s" % path)


func _fail(reason: String) -> void:
	_metrics["hlod_main_view_proof_status"] = "failed"
	_metrics["reason"] = reason
	push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, reason])
	_emit_metrics()
	_cleanup()
	quit(1)


func _check(condition: bool, reason: String) -> bool:
	if not condition:
		_fail(reason)
		return false
	_report.ok()
	return true


func _f32(value: float) -> float:
	return PackedFloat32Array([value])[0]


func _check_sample(sample: Dictionary) -> bool:
	var exact := {
		"hlod_active": true, "hlod_reason": "active", "hlod_selected_nodes": 1,
		"hlod_selected_splats": 2, "hlod_selected_parents": 0,
		"hlod_bound_relative": true, "hlod_bound_atlas_valid": true,
		"hlod_relative_atlas_valid": true,
		"hlod_relative_world_submission_active": false, "stage_metrics_valid": true,
		"stage_cull_route_uid": CPU_ROUTE, "cull_route_uid": CPU_ROUTE,
		"cull_route_reason": CPU_REASON,
		"hlod_cpu_prepare_timing_scope": "cpu_view_admission_selection_draw_upload",
		"sort_route_uid": "INSTANCE.SORT.GPU", "stage_sort_sorted_count": 2,
		"sorted_splats": 2, "rendered_content": true,
		"stage_cull_status": "success", "stage_sort_status": "success",
		"stage_raster_status": "success", "stage_composite_status": "success",
	}
	for key in exact:
		if not _check(sample[key] == exact[key], "%s: expected %s, got %s" % [key, exact[key], sample[key]]):
			return false
	# ObjectID/RID are signed Variant integers; negative values can be valid.
	for key in ["hlod_source_generation", "hlod_view_epoch", "hlod_bound_atlas_rid", "hlod_relative_atlas_rid", "renderer_device_object_id", "server_device_object_id"]:
		if not _check(int(sample[key]) != 0, "%s must be nonzero" % key):
			return false
	# PR-11a-1: between frames the route's one (relative) bundle is bound idle; there is no canonical bundle to restore.
	if not _check(sample["hlod_bound_atlas_rid"] == sample["hlod_relative_atlas_rid"], "The idle relative bundle was not restored"):
		return false
	if not _check(sample["hlod_bound_source_generation"] == sample["hlod_source_generation"], "Restored bundle has a different source generation"):
		return false
	if not _check(sample["renderer_device_object_id"] == sample["server_device_object_id"], "Renderer and actual server RD differ"):
		return false
	var prepare_usec := int(sample["hlod_cpu_prepare_usec"])
	var cut_usec := int(sample["hlod_cpu_cut_usec"])
	if not _check(cut_usec >= 0 and prepare_usec >= cut_usec, "CPU preparation must contain selection duration"):
		return false
	# Match C++ float(usec) * 0.001f, including BOTH float32 rounding steps.
	# Zero ticks are legal for this tiny fixture; no artificial minimum.
	var expected_ms := _f32(_f32(float(prepare_usec)) * _f32(0.001))
	if not _check(float(sample["stage_cull_time_ms"]) == expected_ms, "Stage time differs from measured CPU preparation"):
		return false
	return _check(sample["culling_time_ms"] == sample["stage_cull_time_ms"], "Stage and performance CPU times differ")


func _orthographic_sample_mismatch(sample: Dictionary) -> String:
	# One-route PR-9: an orthographic main view takes the relative HLOD cut, exactly as the perspective view above does
	# (the CPU view admission and selection, the restored idle relative bundle), with its screen error from the orthographic
	# pixels per metre instead of the distance. Path (c), the GPU-culled canonical mode, is no longer its route.
	var exact := {
		"camera_projection": Camera3D.PROJECTION_ORTHOGONAL,
		"hlod_active": true, "hlod_reason": "active",
		"hlod_selected_nodes": 1, "hlod_selected_splats": 2, "hlod_selected_parents": 0,
		"hlod_bound_relative": true, "hlod_bound_atlas_valid": true,
		"hlod_relative_atlas_valid": true,
		"hlod_relative_world_submission_active": false, "stage_metrics_valid": true,
		"stage_cull_route_uid": CPU_ROUTE, "cull_route_uid": CPU_ROUTE,
		"cull_route_reason": CPU_REASON,
		"sort_route_uid": "INSTANCE.SORT.GPU", "stage_sort_sorted_count": 2,
		"sorted_splats": 2, "rendered_content": true,
		"stage_cull_status": "success", "stage_sort_status": "success",
		"stage_raster_status": "success", "stage_composite_status": "success",
	}
	for key in exact:
		if sample[key] != exact[key]:
			return "Orthographic %s: expected %s, got %s" % [key, exact[key], sample[key]]
	return ""


func _check_orthographic_sample(sample: Dictionary, last_positive: Dictionary) -> bool:
	var mismatch := _orthographic_sample_mismatch(sample)
	if not _check(mismatch.is_empty(), mismatch):
		return false
	# The prepared source and valid restored atlas survive the lens change: the same world, bundle and device.
	for key in ["hlod_source_generation", "hlod_bound_source_generation", "hlod_bound_atlas_rid", "hlod_relative_atlas_rid", "renderer_device_object_id", "server_device_object_id"]:
		if not _check(int(sample[key]) != 0 and sample[key] == last_positive[key], "Orthographic %s differs from the admitted perspective identity" % key):
			return false
	for key in ["engine_frame", "frame_count"]:
		if not _check(int(sample[key]) > int(last_positive[key]), "Orthographic %s is not newer than the perspective proof" % key):
			return false
	return true


func _check_orthographic_relative(camera: Camera3D, rd: RenderingDevice, last_positive: Dictionary, deadline: int) -> bool:
	camera.set_orthogonal(2.0, 0.1, 100.0)
	var previous: Dictionary = {}
	var last_mismatch := "no fresh orthographic frame"
	while Time.get_ticks_msec() < deadline:
		await RenderingServer.frame_post_draw
		if Time.get_ticks_msec() >= deadline:
			break
		var stats := _renderer.get_render_stats()
		# A post-draw wake can still expose the previous renderer observation.
		# It cannot count as either of the two new orthographic frames.
		if Engine.get_frames_drawn() <= int(last_positive["engine_frame"]) or int(stats.get("frame_count", -1)) <= int(last_positive["frame_count"]):
			continue
		var sample: Dictionary = {}
		for key in SAMPLE_KEYS:
			if not _check(stats.has(key), "Missing orthographic renderer field: %s" % key):
				return false
			sample[key] = stats[key]
		sample["engine_frame"] = Engine.get_frames_drawn()
		sample["server_device_object_id"] = rd.get_instance_id()
		sample["rendered_content"] = _renderer.has_rendered_content()
		sample["camera_projection"] = camera.projection
		# The lens change is a camera cut: a frame that is not yet on the relative path is not a pass, and two consecutive
		# relative frames must follow before the deadline (the deadline binds the pass).
		last_mismatch = _orthographic_sample_mismatch(sample)
		if not last_mismatch.is_empty():
			previous = {}
			continue
		_metrics["orthographic_samples"] = [sample] if previous.is_empty() else [previous, sample]
		if not _check_orthographic_sample(sample, last_positive):
			return false
		if previous.is_empty() or int(sample["engine_frame"]) != int(previous["engine_frame"]) + 1 or int(sample["frame_count"]) != int(previous["frame_count"]) + 1:
			previous = sample
			continue
		if not _check(int(sample["hlod_content_generation"]) > int(previous["hlod_content_generation"]), "Orthographic cut publication did not advance"):
			return false
		# A functional signal from the orthographic frame: scene RGB on a black background, as for the perspective view.
		var image := get_root().get_texture().get_image()
		if not _check(image != null and not image.is_empty(), "Orthographic post-draw target capture missing"):
			return false
		var path := "user://resident_hlod_main_view_ortho.png"
		if not _check(image.save_png(path) == OK, "Cannot preserve the orthographic viewport capture"):
			return false
		_metrics["orthographic_image_path"] = ProjectSettings.globalize_path(path)
		var nonblack_rgb_pixels := 0
		for y in range(image.get_height()):
			for x in range(image.get_width()):
				var pixel := image.get_pixel(x, y)
				if pixel.r != 0.0 or pixel.g != 0.0 or pixel.b != 0.0:
					nonblack_rgb_pixels += 1
		_metrics["orthographic_image_nonblack_rgb_pixels"] = nonblack_rgb_pixels
		if not _check(nonblack_rgb_pixels > 0 and nonblack_rgb_pixels < image.get_width() * image.get_height(), "The orthographic target must contain scene RGB signal and black background"):
			return false
		return _check(Time.get_ticks_msec() < deadline, "Orthographic proof completed after its deadline")
	_fail("No two consecutive fresh orthographic frames on the relative HLOD path within deadline; last: %s" % last_mismatch)
	return false


# PR-9 negative control: with GS_HLOD_ORTHO_REFUSAL_CONTROL=1 (read by test builds only) the orthographic view is refused
# as before PR-9. Since PR-11a-1 a refused view of a whole-tree world draws NO world splat (path (c), the GPU-culled
# canonical whole tree it drew before, is gone): two consecutive such frames, counted under the view's key, with an all-black
# target (this scene has no objects), after the relative proof; then the variable is cleared again. The deadline binds the pass.
func _check_orthographic_refusal_control(rd: RenderingDevice, deadline: int) -> bool:
	var after_frame := int(_metrics["orthographic_samples"][-1]["frame_count"])
	var before: Dictionary = _renderer.get_render_stats()
	var by_reason_before := int((before.get("hlod_refused_views_by_reason", {}) as Dictionary).get("unsupported_view_or_material", 0))
	OS.set_environment("GS_HLOD_ORTHO_REFUSAL_CONTROL", "1")
	var previous: Dictionary = {}
	var last := {}
	var proved := false
	while Time.get_ticks_msec() < deadline:
		await RenderingServer.frame_post_draw
		if Time.get_ticks_msec() >= deadline:
			break
		var stats := _renderer.get_render_stats()
		if int(stats.get("frame_count", -1)) <= after_frame:
			continue
		var image := get_root().get_texture().get_image()
		var nonblack := -1
		if image != null and not image.is_empty():
			nonblack = 0
			for y in range(image.get_height()):
				for x in range(image.get_width()):
					var pixel := image.get_pixel(x, y)
					if pixel.r != 0.0 or pixel.g != 0.0 or pixel.b != 0.0:
						nonblack += 1
		last = {"frame_count": int(stats.get("frame_count", -1)), "hlod_active": stats.get("hlod_active", null),
				"hlod_reason": stats.get("hlod_reason", ""), "hlod_world_draw_records": int(stats.get("hlod_world_draw_records", -1)),
				"hlod_bound_relative": stats.get("hlod_bound_relative", null),
				"refused_by_reason": int((stats.get("hlod_refused_views_by_reason", {}) as Dictionary).get("unsupported_view_or_material", 0)),
				"refused_by_reason_before": by_reason_before, "image_nonblack_rgb_pixels": nonblack,
				"server_device_object_id": rd.get_instance_id()}
		var refused: bool = last["hlod_active"] == false and str(last["hlod_reason"]) == "unsupported_view_or_material" 				and int(last["hlod_world_draw_records"]) == 0 and bool(last["hlod_bound_relative"]) 				and int(last["refused_by_reason"]) > by_reason_before and int(last["image_nonblack_rgb_pixels"]) == 0
		if not refused:
			previous = {}
			continue
		if not previous.is_empty() and int(last["frame_count"]) == int(previous["frame_count"]) + 1:
			proved = true
			break
		previous = last
	OS.unset_environment("GS_HLOD_ORTHO_REFUSAL_CONTROL")
	_metrics["orthographic_refusal_control"] = last
	if not _check(proved, "Negative control: GS_HLOD_ORTHO_REFUSAL_CONTROL=1 did not refuse the orthographic view with no world splat drawn within the deadline; last: %s" % str(last)):
		return false
	return _check(Time.get_ticks_msec() < deadline, "Orthographic negative control completed after its deadline")


func _deliver_publication_observation(observation: Dictionary) -> void:
	publication_observed.emit(observation)


func _read_publication_on_render_thread(foreign_device: bool, request_id: int) -> void:
	# Only the initial render-thread hook submits copies. Bracket that call here;
	# native metadata separately freezes its actual renderer-frame identity.
	var copy_engine_frame := Engine.get_frames_drawn() if not foreign_device and request_id == 0 else -1
	var observation: Dictionary = _renderer.test_hlod_foreign_device_publication() if foreign_device else _renderer.test_observe_hlod_publication(request_id)
	if not foreign_device and request_id == 0 and bool(observation.get("pending", false)):
		if Engine.get_frames_drawn() != copy_engine_frame:
			observation = {"error": "engine_frame_changed_during_publication_copy", "fatal": true}
		else:
			observation["copy_engine_frame"] = copy_engine_frame
	_deliver_publication_observation.call_deferred(observation)


func _observe_publication(deadline: int, foreign_device := false) -> Dictionary:
	var request_id := 0
	var copy_engine_frame := -1
	while Time.get_ticks_msec() < deadline:
		RenderingServer.call_on_render_thread(_read_publication_on_render_thread.bind(foreign_device, request_id))
		var observation: Dictionary = await publication_observed
		if Time.get_ticks_msec() >= deadline:
			return {"error": "publication_observation_deadline"}
		if not bool(observation.get("pending", false)):
			if not foreign_device and not observation.has("error"):
				if request_id <= 0 or int(observation.get("observation_request_id", 0)) != request_id or copy_engine_frame <= 0:
					return {"error": "publication_observation_request_mismatch", "fatal": true}
				# Preserve the initial copy interval across all callbacks/polls.
				observation["engine_frame"] = copy_engine_frame
			return observation
		var observed_request := int(observation.get("observation_request_id", 0))
		if observed_request <= 0 or (request_id != 0 and request_id != observed_request):
			return {"error": "publication_observation_request_mismatch", "fatal": true}
		if request_id == 0:
			copy_engine_frame = int(observation.get("copy_engine_frame", -1))
			if copy_engine_frame <= 0:
				return {"error": "publication_copy_engine_frame_missing", "fatal": true}
		request_id = observed_request
		# Keep the actual renderer/GPU moving; no blocking readback or fresh timeout.
		await RenderingServer.frame_post_draw
	return {"error": "publication_observation_deadline"}


func _check_current_publication(observation: Dictionary, source: GaussianData, count: int) -> bool:
	if not _check(not observation.has("error"), "Actual publication readback failed: %s" % observation.get("error", "")):
		return false
	if not _check(observation.get("readback_complete", false) and int(observation.get("readback_completed_mask", 0)) == 15 and int(observation.get("observation_request_id", 0)) > 0 and int(observation.get("copy_renderer_frame", -1)) == int(observation["stats"]["frame_count"]) and int(observation.get("readback_poll_renderer_frame", -1)) >= int(observation.get("copy_renderer_frame", 0)), "Complete matching asynchronous GPU snapshot missing"):
		return false
	for pair in [["atlas_hex", "source_leaf_hex"], ["instance_hex", "expected_instance_hex"], ["grading_hex", "expected_grading_hex"]]:
		if not _check(not str(observation.get(pair[0], "")).is_empty() and observation.get(pair[0]) == observation.get(pair[1]), "Current %s differs from actual source/instance/grading" % pair[0]):
			return false
	if not _check(observation["source_data_id"] == source.get_instance_id(), "Publication belongs to an obsolete source"):
		return false
	if not _check(observation["input_current"] and int(observation["input_source_generation"]) != 0, "Current HLOD input snapshot missing"):
		return false
	# The bound atlas is complete: every leaf, then (relative bundle, PR-11a-1) every parent the hook packed and compared.
	return _check(observation["bound_atlas_count"] == count + int(observation.get("bound_parent_count", -1)) and observation["source_leaf_count"] == count, "Current complete leaf atlas missing")


func _check_current_gpu_count(observation: Dictionary, expected_count: int, active: bool) -> bool:
	var gpu: Dictionary = observation.get("gpu_sort_count", {})
	var stats: Dictionary = observation["stats"]
	var header := str(gpu.get("header_hex", "")).hex_decode()
	if not _check(gpu.get("header_bytes", 0) == 24 and header.size() == 24, "Complete actual IndirectDispatchLayout readback missing"):
		return false
	var fields := ["dispatch_x", "dispatch_y", "dispatch_z", "element_count", "overflow_flag", "unclamped_total"]
	var expected := [ceili(float(expected_count) / 256.0), 1, 1, expected_count, 0, expected_count]
	for i in range(fields.size()):
		if not _check(gpu.get(fields[i], -1) == expected[i] and header.decode_u32(i * 4) == expected[i], "Actual GPU %s does not match this complete visible fixture" % fields[i]):
			return false
	for key in ["source_data_id", "input_source_generation", "device_instance_id"]:
		if not _check(int(gpu.get(key, 0)) != 0 and gpu[key] == observation[key], "Actual GPU count belongs to another %s" % key):
			return false
	if not _check(int(gpu.get("count_buffer_rid", 0)) != 0 and gpu.get("relative") == active and gpu.get("renderer_frame") == stats["frame_count"] and int(gpu.get("pass_frame", -2)) + 1 == int(stats["frame_count"]), "Actual GPU count route/frame is stale"):
		return false
	var async_count: Dictionary = observation.get("async_sort_count", {})
	return _check(async_count.has("valid") and int(async_count.get("sample_pass_frame", -1)) >= 0 and int(async_count["sample_pass_frame"]) <= int(gpu["pass_frame"]) and int(async_count.get("element_count", -1)) >= 0, "Separate async count provenance missing")


# Each transition of the publication proof is its own asynchronous wait with its own wall-clock bound (tests/AGENTS.md):
# take the deadline immediately before requesting the change, so the bake, the rebuild frame and the readback all count.
# One shared bound over the whole serial proof (startup warm-up, orthographic fallback and 21 transitions, ~0.3 s each
# on a dev build) made the verdict a function of runner speed times step count: on the GPU runner the last step
# (the multi-level LOD fixture) intermittently ran out of the shared 10 s while every transition completed in the same
# renderer frames as on a passing run (#1542). The bound per step is the scenario's TIMEOUT_MSEC, unchanged.
func _step_deadline() -> int:
	return Time.get_ticks_msec() + TIMEOUT_MSEC


func _wait_publication(source: GaussianData, count: int, active: bool, reason: String, deadline: int, after_frame: int, instance_before: Dictionary = {}) -> Dictionary:
	var last_seen := "no observation"
	while Time.get_ticks_msec() < deadline:
		await RenderingServer.frame_post_draw
		var observation := await _observe_publication(deadline)
		if Time.get_ticks_msec() >= deadline:
			break
		if observation.has("error"):
			if bool(observation.get("fatal", false)):
				_fail("Admitted publication readback failed: %s" % observation["error"])
				return {}
			last_seen = "observation error %s" % observation["error"]
			continue # Only a genuinely absent or obsolete contract is warmup.
		var stats: Dictionary = observation["stats"]
		if int(stats["frame_count"]) <= after_frame or int(observation["engine_frame"]) <= _last_publication_engine_frame:
			continue
		# As soon as the renderer has current B, ANY bound A payload is a failure,
		# including observations before the requested fallback/recovery completes.
		if observation["source_data_id"] == source.get_instance_id():
			if not _check_current_publication(observation, source, count):
				return {}
		else:
			continue
		if not instance_before.is_empty():
			for key in ["source_data_id", "source_revision", "source_payload_hex", "input_source_generation", "device_instance_id", "current_grading_generation", "grading_hex", "relative_capacity"]:
				if not _check(observation[key] == instance_before[key], "Instance-generation probe changed another identity: %s" % key):
					return {}
			if not _check(int(observation["current_instance_generation"]) > int(instance_before["current_instance_generation"]), "Actual director instance generation did not advance"):
				return {}
			if not _check(not observation["prepared_current"], "Changed instance generation retained the prepared HLOD route under an armed rebuild failure"):
				return {}
		if bool(stats["hlod_active"]) != active or stats["hlod_reason"] != reason:
			last_seen = "hlod_active %s reason %s" % [stats["hlod_active"], stats["hlod_reason"]]
			continue
		var stages_succeeded := bool(stats["stage_metrics_valid"])
		for key in ["stage_cull_status", "stage_sort_status", "stage_raster_status", "stage_composite_status"]:
			stages_succeeded = stages_succeeded and stats[key] == "success"
		if not stages_succeeded:
			continue
		_metrics["last_publication_observation"] = observation
		# PR-11a-1: an active route restores its idle relative bundle; a refused publication draws through the resident
		# direct publisher (path (b), not relative). There is no canonical HLOD bundle any more.
		if not _check(observation["rendered_content"] and stats["sort_route_uid"] == "INSTANCE.SORT.GPU" and bool(stats["hlod_bound_relative"]) == active, "Current route did not render or restored the wrong contract"):
			return {}
		if not _check(bool(observation["prepared_current"]) == active, "Prepared eligibility differs from publication phase"):
			return {}
		if not active:
			if not _check(int(observation["prepared_source_generation"]) == 0 and int(observation["failure_hits"]) > 0, "Failure seam did not invalidate the previous prepared route"):
				return {}
		if active:
			if not _check(int(observation["prepared_source_generation"]) == int(observation["input_source_generation"]) and int(stats["hlod_selected_splats"]) > 0, "Prepared cut identity or selected payload missing"):
				return {}
		if not active:
			if not _check(stats["hlod_selected_nodes"] == 0 and stats["hlod_selected_splats"] == 0 and stats["hlod_selected_parents"] == 0, "Canonical fallback retained a selected cut"):
				return {}
		# These statistics retain their asynchronous CPU-sample semantics. Require
		# exact current GPU coverage from the actual route's count buffer instead.
		if not _check_current_gpu_count(observation, int(stats["hlod_selected_splats"]) if active else count, active):
			return {}
		_last_publication_engine_frame = int(observation["engine_frame"])
		# Report-only margin of this step to its own bound, so CI shows how close a runner comes to it.
		_metrics["publication_step_margins"].append({"reason": reason, "frame_count": int(stats["frame_count"]), "remaining_msec": deadline - Time.get_ticks_msec()})
		return observation
	_fail("Publication transition did not complete within deadline: %s (last: %s)" % [reason, last_seen])
	return {}


# PR-11a-3b-2 (plan section 2.4): a refused publication of a route-owned frame brakes loudly. hlod_reason keeps the concrete
# key, the brake names its cause, counts the frame and leaves this world-only scene empty. The brake holds only a contract
# that is still current, and these refusals sit in the candidate build, which runs only for a contract that is not, so no
# hold is expected here; path (b) is not entered and nothing is bound, so there is no atlas to read back: the proof is the stats.
func _wait_refusal(source: GaussianData, reason: String, cause: String, deadline: int, before: Dictionary) -> Dictionary:
	var before_stats: Dictionary = before["stats"]
	var brakes_before := int(before_stats.get("hlod_emergency_brake_frames", -1))
	var entries_before := int(before_stats.get("resident_direct_entries", -1))
	if not _check(brakes_before >= 0 and entries_before >= 0, "Render stats hlod_emergency_brake_frames/resident_direct_entries are not published"):
		return {}
	var last_seen := "no frame"
	while Time.get_ticks_msec() < deadline:
		await RenderingServer.frame_post_draw
		var stats: Dictionary = _renderer.get_render_stats()
		# Every frame after the change: path (b) is never entered, whatever the frame shows.
		if not _check(int(stats.get("resident_direct_entries", -1)) == entries_before, "A refused route frame entered path (b) (last cause %s)" % stats.get("resident_direct_last_reason", "")):
			return {}
		# A refused frame is skipped before the raster pass, so frame_count (drawn frames) does not advance; the engine frame
		# and the brake's frame counter do.
		if Engine.get_frames_drawn() <= _last_publication_engine_frame:
			continue
		if bool(stats["hlod_active"]) or stats["hlod_reason"] != reason or int(stats.get("hlod_emergency_brake_frames", 0)) <= brakes_before:
			last_seen = "hlod_active %s reason %s brake %s" % [stats["hlod_active"], stats["hlod_reason"], stats.get("hlod_emergency_brake_reason", "")]
			continue
		if not _check(stats.get("hlod_emergency_brake_reason", "") == "hlod_emergency_brake:" + cause, "Brake cause %s, expected %s" % [stats.get("hlod_emergency_brake_reason", ""), cause]):
			return {}
		if not _check(stats.get("hlod_emergency_brake_action", "") == "empty", "The brake did not leave the refused world-only frame empty (action %s): a retained contract survived the change" % stats.get("hlod_emergency_brake_action", "")):
			return {}
		if not _check(not bool(stats["hlod_bound_relative"]) and not bool(stats["hlod_bound_atlas_valid"]), "A refused frame still binds an HLOD bundle"):
			return {}
		if not _check(int(stats["hlod_selected_nodes"]) == 0 and int(stats["hlod_selected_splats"]) == 0 and int(stats["hlod_selected_parents"]) == 0, "A refused frame retained a selected cut"):
			return {}
		var stages_succeeded := bool(stats["stage_metrics_valid"])
		for key in ["stage_cull_status", "stage_sort_status", "stage_raster_status", "stage_composite_status"]:
			stages_succeeded = stages_succeeded and stats[key] == "success"
		if not _check(not stages_succeeded, "A refused frame reports every stage as success"):
			return {}
		var hits := int(_renderer.test_get_hlod_publication_failure_hits())
		if not _check(hits > 0, "Failure seam was not reached"):
			return {}
		var refusal := {"stats": stats.duplicate(true), "engine_frame": Engine.get_frames_drawn(), "failure_hits": hits,
			"source_data_id": source.get_instance_id(), "max_splats": _renderer.get_max_splats()}
		_last_publication_engine_frame = int(refusal["engine_frame"])
		_metrics["publication_step_margins"].append({"reason": reason, "frame_count": int(stats["frame_count"]), "remaining_msec": deadline - Time.get_ticks_msec()})
		return refusal
	_fail("Publication refusal did not complete within deadline: %s (last: %s)" % [reason, last_seen])
	return {}


# PR-11a-3c2: an object asset of `count` splats (a row behind the world, off its rows), for the capacity transition.
func _capacity_asset(count: int) -> GaussianSplatAsset:
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(count)
	var positions := PackedFloat32Array()
	var scales := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	for i in range(count):
		positions.append_array([-1.0 + 2.0 * float(i) / float(count), -1.5, -8.0])
		scales.append_array([0.01, 0.01, 0.01])
		rotations.append_array([0.0, 0.0, 0.0, 1.0])
	asset.set_positions(positions)
	asset.set_scales(scales)
	asset.set_rotations(rotations)
	return asset


func _transition_data(serial: int, count := 2) -> GaussianData:
	var data := GaussianData.new()
	data.resize(count)
	var positions := PackedVector3Array()
	var scales := PackedVector3Array()
	var rotations: Array[Quaternion] = []
	var opacities := PackedFloat32Array()
	var coefficients := PackedFloat32Array()
	for i in range(count):
		positions.append(Vector3(0.125 + i * 0.125 + serial * 0.03125, 0.125 + (i % 2) * 0.25, -4.0))
		scales.append(Vector3(0.0625, 0.0625, 0.0625))
		rotations.append(Quaternion())
		opacities.append(0.75)
		# Genuine SH3: DC, first order and all twelve higher-order coefficients.
		for coefficient in range(16 * 3):
			coefficients.append((serial + 1) * 0.015625 + (coefficient % 7) * 0.001953125)
	data.set_positions(positions)
	data.set_scales(scales)
	data.set_rotations(rotations)
	data.set_opacities(opacities)
	data.set_spherical_harmonics(coefficients)
	return data


func _replace_transition_world(serial: int) -> GaussianSplatWorld:
	var world := GaussianSplatWorld.new()
	world.gaussian_data = _transition_data(serial)
	if not _check(world.bake_hlod() == OK and world.has_hlod_tree(), "Actual transition source bake failed"):
		return null
	_node.world = world
	_node.apply_world()
	return world


func _run_publication_and_lod_proof(camera: Camera3D) -> bool:
	for method in ["test_set_hlod_publication_failure", "test_get_hlod_publication_failure_hits", "test_observe_hlod_publication", "test_hlod_foreign_device_publication", "test_set_hlod_grading", "test_bake_hlod_small_leaf_fixture"]:
		if not _check(_renderer.has_method(method), "Required native test hook missing: %s" % method):
			return false
	camera.set_perspective(70.0, 0.1, 100.0)
	_last_publication_engine_frame = int(_metrics["orthographic_samples"][-1]["engine_frame"])
	_metrics["publication_transitions"] = []
	_metrics["identity_transitions"] = []
	_metrics["publication_step_margins"] = []
	# Every request below takes a fresh step deadline right before the change (see _step_deadline).
	var deadline := _step_deadline()
	var world := _replace_transition_world(1)
	if world == null:
		return false
	var before := await _wait_publication(world.gaussian_data, 2, true, "active", deadline, int(_metrics["orthographic_samples"][-1]["frame_count"]))
	if before.is_empty():
		return false
	var failure_reasons := ["hlod_sort_allocation_failed", "resource_ledger_warmup_or_unavailable", "hlod_candidate_memory_limit", "hlod_candidate_allocation_failed", "hlod_candidate_readiness_or_memory_failed"]
	# PR-11a-3b-2: the emergency brake's cause for each failure (failure 5 persists, so the same-frame rebuild fails too).
	var brake_causes := ["sort_allocation_failed", "resource_ledger_unavailable", "candidate_memory_limit", "candidate_allocation_failed", "same_frame_rebuild_failed"]
	for failure in range(1, 6):
		deadline = _step_deadline()
		_renderer.test_set_hlod_publication_failure(failure)
		world = _replace_transition_world(failure + 1)
		if world == null:
			return false
		var refused := await _wait_refusal(world.gaussian_data, failure_reasons[failure - 1], brake_causes[failure - 1], deadline, before)
		if refused.is_empty():
			return false
		deadline = _step_deadline()
		_renderer.test_set_hlod_publication_failure(0)
		var recovered := await _wait_publication(world.gaussian_data, 2, true, "active", deadline, int(refused["stats"]["frame_count"]))
		if recovered.is_empty():
			return false
		# PR-11a-3b-2: the refused frame binds nothing (path (b) is gone from route frames), so the A-to-B discrimination of
		# payload identity compares the recovered B with A; the refused frame names B's source (source_data_id).
		if not _check(recovered["source_payload_hex"] != before["source_payload_hex"] and recovered["source_data_id"] != before["source_data_id"] and recovered["input_source_generation"] != before["input_source_generation"], "A-to-B fixture failed to discriminate payload identity"):
			return false
		if not _check(recovered["source_first_order_count"] == 3 and recovered["source_high_order_count"] == 12, "Transition must preserve complete SH3 payload"):
			return false
		if not _check(recovered["source_data_id"] == refused["source_data_id"], "Recovery changed current B identity"):
			return false
		_metrics["publication_transitions"].append({"failure": failure, "before": before, "refused": refused, "recovered": recovered})
		before = recovered
	# Instance, grading-default and draw-capacity changes with the same source
	# must also invalidate retained contracts before a failed rebuild.
	var previous_max := _renderer.get_max_splats()
	var capacity_reserve := 0
	var capacity_node: GaussianSplatNode3D = null
	for change in ["instance", "grading", "capacity"]:
		deadline = _step_deadline()
		_renderer.test_set_hlod_publication_failure(4)
		if change == "instance":
			# The world row is identity even when world opacity changes. Exercise
			# the actual director generation by adding/removing a real instance.
			# Since PR1b a node instance no longer takes the world off the HLOD
			# route (it is a row of the same bundle); adding one still changes the
			# asset set, which is what forces this rebuild (and so the armed
			# failure). The node is gone again before another frame is rendered,
			# so the recovered route is the world alone.
			var asset := GaussianSplatAsset.new()
			asset.set_splat_count(1)
			asset.set_positions(PackedFloat32Array([0.125, 0.125, -4.0]))
			asset.set_scales(PackedFloat32Array([0.0625, 0.0625, 0.0625]))
			asset.set_rotations(PackedFloat32Array([0.0, 0.0, 0.0, 1.0]))
			var transient := GaussianSplatNode3D.new()
			transient.set_splat_asset(asset)
			_scene.add_child(transient)
			transient.force_update()
			_scene.remove_child(transient)
			transient.free()
			# Keep the admitted world/snapshot unchanged: reapplying the world
			# would independently invalidate it and mask a missing instance guard.
		elif change == "grading":
			var grading := ColorGradingResource.new()
			grading.exposure = 0.25
			_renderer.test_set_hlod_grading(grading)
		else:
			# PR-11a-3c2: max_splats no longer moves the bundle's capacity inside the route's splat reserve (and a value
			# below the world's coarsest cut is refused, checked below). The capacity change is an object whose splats
			# exceed the reserve: the bundle must be rebuilt with a larger capacity. It stays until the refusal is seen.
			capacity_reserve = int(before["stats"].get("hlod_route_splat_reserve", 0))
			if not _check(capacity_reserve > 0, "Capacity control: the route fixed no splat reserve"):
				return false
			capacity_node = GaussianSplatNode3D.new()
			capacity_node.set_splat_asset(_capacity_asset(capacity_reserve + 64))
			_scene.add_child(capacity_node)
			capacity_node.force_update()
		# PR-11a-3b-2: an identity change that did not invalidate the retained contract would leave it current, so the
		# publication would skip the candidate build (and failure 4) and keep drawing the old bundle; _wait_refusal requires
		# the brake's empty frame, so the guard of each identity is what is proven here.
		var refused := await _wait_refusal(world.gaussian_data, "hlod_candidate_allocation_failed", "candidate_allocation_failed", deadline, before)
		if refused.is_empty():
			return false
		if change == "capacity":
			refused["capacity_reserve"] = capacity_reserve
			refused["capacity_object_splats"] = capacity_reserve + 64
			refused["max_splats_before"] = previous_max
			# Review D2: with the failure disarmed and the object still there, the bundle is rebuilt for it and its capacity grows
			# past the reserve. Sampled before the object leaves.
			_renderer.test_set_hlod_publication_failure(0)
			var grown := {}
			var grow_deadline := _step_deadline()
			var grow_seen := "no frame"
			while Time.get_ticks_msec() < grow_deadline:
				await RenderingServer.frame_post_draw
				var gs: Dictionary = _renderer.get_render_stats()
				grow_seen = "active %s capacity %s reason %s" % [gs.get("hlod_active", "MISSING"), gs.get("hlod_relative_capacity", "MISSING"), gs.get("hlod_last_rebuild_reason", "MISSING")]
				if bool(gs.get("hlod_active", false)) and int(gs.get("hlod_relative_capacity", -1)) > capacity_reserve:
					grown = {"relative_capacity": int(gs["hlod_relative_capacity"]), "rebuild_reason": str(gs.get("hlod_last_rebuild_reason", "MISSING")),
						"frame_count": int(gs.get("frame_count", -1))}
					break
			if not _check(not grown.is_empty(), "Capacity control: the bundle never grew past the reserve %d (last seen: %s)" % [capacity_reserve, grow_seen]):
				return false
			# The contract check prices the capacity from the prepared region (without the new object), so on this whole-tree
			# world the object is caught by the asset-set branch, which rebuilds at the grown capacity (the oracle above). The
			# capacity branch itself is proven by the max_splats raise above the reserve (test_hlod_present_target_gpu.cpp).
			if not _check(str(grown["rebuild_reason"]).ends_with(":asset_set_not_streamed"), "Capacity control: the bundle was not rebuilt for the new object (%s)" % grown["rebuild_reason"]):
				return false
			refused["capacity_grown"] = grown
			_scene.remove_child(capacity_node)
			capacity_node.free()
			capacity_node = null
			# The splats of a removed object stay packed behind the world until the next full packing (#2048), and the world
			# draws on. The atlas is read back whole and has to be the world alone, so a new grading, as above, packs it anew.
			var kept := false
			var kept_deadline := _step_deadline()
			while Time.get_ticks_msec() < kept_deadline and not kept:
				await RenderingServer.frame_post_draw
				var ks: Dictionary = _renderer.get_render_stats()
				kept = Time.get_ticks_msec() < kept_deadline and bool(ks.get("hlod_active", false)) and int(ks.get("hlod_world_draw_records", 0)) > 0 and int(ks.get("hlod_instance_unused_records", -1)) == capacity_reserve + 64
			if not _check(kept, "Capacity control: the world does not draw over the kept splats of the removed object"):
				return false
			var same_grading := ColorGradingResource.new()
			same_grading.exposure = 0.25
			_renderer.test_set_hlod_grading(same_grading)
			if not _check(int(refused["max_splats"]) == previous_max, "Capacity control changed max_splats"):
				return false
		deadline = _step_deadline()
		_renderer.test_set_hlod_publication_failure(0)
		var recovered := await _wait_publication(world.gaussian_data, 2, true, "active", deadline, int(refused["stats"]["frame_count"]))
		if recovered.is_empty():
			return false
		# The instance generation moved twice (node added, removed) and the grading change stays: both show in the recovery.
		if change == "instance" and not _check(int(recovered["current_instance_generation"]) > int(before["current_instance_generation"]), "Actual director instance generation did not advance"):
			return false
		if change == "grading" and not _check(recovered["grading_hex"] != before["grading_hex"] and int(recovered["current_grading_generation"]) > int(before["current_grading_generation"]), "Grading control did not change real GPU grading data"):
			return false
		_metrics["identity_transitions"].append({"change": change, "before": before, "refused": refused, "recovered": recovered})
		before = recovered
	# PR-11a-3c2: max_splats 1 is below the world's coarsest cut (its two splats): refused with its key, the old value stays,
	# and the world keeps drawing.
	deadline = _step_deadline()
	var refusals_before := int(_renderer.get_render_stats().get("max_splats_refusals", -1))
	_renderer.set_max_splats(1)
	var refusal_stats: Dictionary = _renderer.get_render_stats()
	var after_refusal := await _wait_publication(world.gaussian_data, 2, true, "active", deadline, int(before["stats"]["frame_count"]))
	if after_refusal.is_empty():
		return false
	_metrics["max_splats_refusal"] = {"max_splats_before": previous_max, "max_splats_after": _renderer.get_max_splats(),
		"refusals_before": refusals_before, "refusals_after": int(refusal_stats.get("max_splats_refusals", -1)),
		"last_refusal": str(refusal_stats.get("max_splats_last_refusal", "")), "after": after_refusal}
	if not _check(_renderer.get_max_splats() == previous_max and str(refusal_stats.get("max_splats_last_refusal", "")) == "max_splats_below_coarsest_cut", "max_splats 1 below the coarsest cut was not refused (max_splats %d, refusal %s)" % [_renderer.get_max_splats(), refusal_stats.get("max_splats_last_refusal", "")]):
		return false
	before = after_refusal
	deadline = _step_deadline()
	var foreign := await _observe_publication(deadline, true)
	if not _check(not foreign.has("error") and int(foreign.get("original_device", 0)) != 0 and int(foreign.get("foreign_device", 0)) != 0 and foreign.get("original_device") != foreign.get("foreign_device"), "Actual second RenderingDevice probe missing"):
		return false
	if not _check(not foreign["publication_succeeded"] and not foreign["prepared_retained"], "Foreign device published or retained first-device HLOD resources"):
		return false
	deadline = _step_deadline()
	var device_recovered := await _wait_publication(world.gaussian_data, 2, true, "active", deadline, int(before["stats"]["frame_count"]))
	if device_recovered.is_empty():
		return false
	_metrics["device_transition"] = {"before": before, "foreign": foreign, "recovered": device_recovered}
	# Existing real baker, only a smaller leaf size for a bounded multi-level fixture.
	deadline = _step_deadline()
	var parent_world := _renderer.test_bake_hlod_small_leaf_fixture(_transition_data(0, 8)) as GaussianSplatWorld
	if not _check(parent_world != null and parent_world.has_hlod_tree(), "Actual multi-level fixture bake failed"):
		return false
	_node.world = parent_world
	_node.set_hlod_tau_px(10000.0)
	_node.apply_world()
	var lod_on := await _wait_publication(parent_world.gaussian_data, 8, true, "active", deadline, int(device_recovered["stats"]["frame_count"]))
	if lod_on.is_empty():
		return false
	if not _check(int(lod_on["stats"]["hlod_selected_parents"]) > 0 and int(lod_on["stats"]["hlod_selected_splats"]) < 8, "LOD-on fixture did not select a reduced parent representation"):
		return false
	deadline = _step_deadline()
	_node.set_lod_enabled(false)
	# One-route PR-7 (OD-3): LOD off stays on the HLOD route as the leaves cut: every leaf at full detail, no parent.
	var lod_off := await _wait_publication(parent_world.gaussian_data, 8, true, "active", deadline, int(lod_on["stats"]["frame_count"]))
	if lod_off.is_empty():
		return false
	if not _check(int(lod_off["stats"]["hlod_selected_parents"]) == 0 and int(lod_off["stats"]["hlod_selected_splats"]) == 8, "LOD-off did not draw the complete leaves cut (8 leaf splats, no parent)"):
		return false
	var over_cap := await _run_lod_off_over_cap(int(lod_off["stats"]["frame_count"]))
	if over_cap.is_empty():
		return false
	deadline = _step_deadline()
	_node.set_lod_enabled(true)
	var lod_reenabled := await _wait_publication(parent_world.gaussian_data, 8, true, "active", deadline, int(over_cap["frame_count"]))
	if lod_reenabled.is_empty():
		return false
	if not _check(int(lod_reenabled["stats"]["hlod_selected_parents"]) > 0 and int(lod_reenabled["stats"]["hlod_selected_splats"]) < 8, "LOD re-enable did not restore parent selection"):
		return false
	_metrics["lod_policy_transition"] = {"on": lod_on, "off": lod_off, "off_over_cap": over_cap, "reenabled": lod_reenabled}
	return _check(Time.get_ticks_msec() < deadline, "Publication and LOD proof completed after its step deadline")


# One-route PR-7 (OD-3) and PR-11a-3c2: with LOD off the world's cut is every leaf, so a max_splats below the fixture's 8 leaf
# splats is refused when it is set (max_splats_below_coarsest_cut): the old value stays and the world keeps drawing its
# complete leaves cut on the HLOD route. (Before c2 the value was set and every frame refused the leaves cut as
# hlod_lod_off_leaves_not_admitted.) Own wall-clock bound (tests/AGENTS.md).
func _run_lod_off_over_cap(after_frame: int) -> Dictionary:
	var deadline := _step_deadline()
	var before: Dictionary = _renderer.get_render_stats()
	var refusals_before := int(before.get("max_splats_refusals", -1))
	if not _check(refusals_before >= 0, "Render stat max_splats_refusals is not published"):
		return {}
	var max_splats := _renderer.get_max_splats()
	_renderer.set_max_splats(4)
	var refusal: Dictionary = _renderer.get_render_stats()
	var max_after := _renderer.get_max_splats()
	var sample := {}
	var expired := false
	while Time.get_ticks_msec() < deadline:
		await RenderingServer.frame_post_draw
		# The deadline binds the observation (tests/AGENTS.md): a frame that ended past it is a failure, never a pass.
		if Time.get_ticks_msec() >= deadline:
			expired = true
			break
		var stats: Dictionary = _renderer.get_render_stats()
		if int(stats.get("frame_count", 0)) <= after_frame or str(stats.get("hlod_reason", "")) != "active":
			continue
		sample = {}
		for key in ["frame_count", "hlod_active", "hlod_reason", "hlod_selected_nodes", "hlod_selected_splats", "hlod_selected_parents",
				"hlod_world_draw_records", "hlod_bound_relative", "cull_route_uid", "max_splats_refusals", "max_splats_last_refusal"]:
			sample[key] = stats.get(key)
		break
	if max_after != max_splats:
		_renderer.set_max_splats(max_splats) # Restored on every path, before any verdict.
	if sample.is_empty():
		_fail("LOD-off with max_splats below the leaves: the world did not keep drawing within its deadline%s" % (" (the step deadline passed while waiting for a frame)" if expired else ""))
		return {}
	sample["max_splats_before"] = max_splats
	sample["max_splats_after"] = max_after
	sample["refusals_before"] = refusals_before
	sample["refusal_key"] = str(refusal.get("max_splats_last_refusal", ""))
	if not _check(max_after == max_splats and sample["refusal_key"] == "max_splats_below_coarsest_cut" and int(refusal.get("max_splats_refusals", 0)) == refusals_before + 1, "LOD-off: max_splats 4 below the 8 leaves was not refused (max_splats %d -> %d, key %s)" % [max_splats, max_after, sample["refusal_key"]]):
		return {}
	# The world keeps drawing its complete leaves cut on the HLOD route.
	if not _check(int(sample["hlod_selected_splats"]) == 8 and int(sample["hlod_selected_parents"]) == 0 and int(sample["hlod_world_draw_records"]) > 0, "LOD-off after the refusal did not draw the complete leaves cut"):
		return {}
	if not _check(bool(sample["hlod_active"]) and str(sample["cull_route_uid"]) == CPU_ROUTE, "LOD-off after the refusal left the HLOD route"):
		return {}
	return sample


func _run() -> void:
	# A bare --script can start the editor's project manager and still render
	# this scene behind its UI. Assert actual context before creating anything.
	_metrics["project_file_present"] = FileAccess.file_exists("res://project.godot")
	_metrics["project_path"] = ProjectSettings.globalize_path("res://")
	_metrics["editor_hint"] = Engine.is_editor_hint()
	_metrics["initial_root_children"] = get_root().get_child_count()
	if not _check(_metrics["project_file_present"] and not _metrics["editor_hint"], "A native game project, without editor or project manager, is required"):
		return
	if not _check(_metrics["initial_root_children"] == 0, "Foreign root children would contaminate the main-view proof"):
		return
	var rd := RenderingServer.get_rendering_device()
	if not _check(rd != null and not OS.has_feature("headless"), "Native RD main-view runtime required"):
		return
	# This process owns these settings; nothing is saved to the project.
	ProjectSettings.set_setting("rendering/gaussian_splatting/instance_pipeline/enabled", true)
	ProjectSettings.set_setting("rendering/gaussian_splatting/sorting/force_cpu_sort", false)
	ProjectSettings.set_setting("rendering/gaussian_splatting/compression/per_chunk_quantization", 0)
	ProjectSettings.emit_signal("settings_changed")
	get_root().size = Vector2i(64, 64)
	get_root().use_taa = false
	get_root().msaa_3d = Viewport.MSAA_DISABLED
	RenderingServer.set_default_clear_color(Color.BLACK)
	# ADR one-route section 12.7 (PR-1): the objects-only bundle first, in its own scene without a world (own bound).
	if not await _run_node_only_proof():
		return
	# PR-11b (OD-4a): painterly is refused renderer-wide; the world and the objects draw as without it (own bound).
	if not await _run_painterly_refusal_proof():
		return

	var data := GaussianData.new()
	data.resize(2)
	data.set_positions(PackedVector3Array([Vector3(0.125, 0.125, -4.0), Vector3(0.375, 0.125, -4.0)]))
	data.set_scales(PackedVector3Array([Vector3(0.125, 0.125, 0.125), Vector3(0.125, 0.125, 0.125)]))
	var rotations: Array[Quaternion] = [Quaternion(), Quaternion()]
	data.set_rotations(rotations)
	data.set_opacities(PackedFloat32Array([0.75, 0.75]))
	data.set_spherical_harmonics(PackedFloat32Array([0.0, 0.0, 0.0, 0.0, 0.0, 0.0]))
	var world := GaussianSplatWorld.new()
	world.gaussian_data = data
	if not _check(world.bake_hlod() == OK and world.has_hlod_tree(), "Actual two-splat HLOD bake failed"):
		return
	_scene = Node3D.new()
	get_root().add_child(_scene)
	var camera := Camera3D.new()
	camera.fov = 70.0
	camera.near = 0.1
	camera.far = 100.0
	_scene.add_child(camera)
	camera.make_current()
	_node = GaussianSplatWorld3D.new()
	_node.set_auto_apply_on_ready(false)
	_node.world = world
	_scene.add_child(_node)
	_node.apply_world()
	var deadline := Time.get_ticks_msec() + TIMEOUT_MSEC
	var previous: Dictionary = {}
	while Time.get_ticks_msec() < deadline:
		await RenderingServer.frame_post_draw
		if Time.get_ticks_msec() >= deadline:
			break
		_renderer = _node.get_renderer()
		if _renderer == null:
			continue
		var stats := _renderer.get_render_stats()
		_metrics["last_hlod_reason"] = stats.get("hlod_reason", "missing")
		if not bool(stats.get("hlod_active", false)):
			previous = {}
			continue
		var sample: Dictionary = {}
		for key in SAMPLE_KEYS:
			if not _check(stats.has(key), "Missing actual renderer field: %s" % key):
				return
			sample[key] = stats[key]
		sample["engine_frame"] = Engine.get_frames_drawn()
		sample["server_device_object_id"] = rd.get_instance_id()
		sample["rendered_content"] = _renderer.has_rendered_content()
		_metrics["samples"] = [sample] if previous.is_empty() else [previous, sample]
		if not _check_sample(sample):
			return
		if previous.is_empty() or int(sample["engine_frame"]) != int(previous["engine_frame"]) + 1 or int(sample["frame_count"]) != int(previous["frame_count"]) + 1:
			previous = sample
			continue
		for key in ["hlod_source_generation", "hlod_view_epoch", "hlod_relative_atlas_rid", "server_device_object_id"]:
			if not _check(sample[key] == previous[key], "%s changed across consecutive static frames" % key):
				return
		if not _check(int(sample["hlod_content_generation"]) > int(previous["hlod_content_generation"]), "Cut publication did not advance"):
			return
		_metrics["capture_root_children"] = get_root().get_child_count()
		_metrics["capture_scene_is_only_root_child"] = get_root().get_child_count() == 1 and get_root().get_child(0) == _scene
		if not _check(_metrics["capture_scene_is_only_root_child"], "Capture root contains content outside the test scene"):
			return
		var image := get_root().get_texture().get_image()
		if not _check(image != null and not image.is_empty(), "Actual post-draw target capture missing"):
			return
		# Preserve a real image even if dimensions or visible signal fail below.
		var path := "user://resident_hlod_main_view.png"
		if not _check(image.save_png(path) == OK, "Cannot preserve actual viewport capture"):
			return
		_metrics["image_path"] = ProjectSettings.globalize_path(path)
		_metrics["image_sha256"] = FileAccess.get_sha256(path)
		_metrics["image_width"] = image.get_width()
		_metrics["image_height"] = image.get_height()
		if not _check(image.get_size() == Vector2i(64, 64), "Actual target must be exactly 64x64"):
			return
		# Functional signal only: positive RGB from the scene, plus unchanged
		# black background. No luma tolerance or per-splat/SH/quality claim.
		var nonblack_rgb_pixels := 0
		for y in range(image.get_height()):
			for x in range(image.get_width()):
				var pixel := image.get_pixel(x, y)
				if pixel.r != 0.0 or pixel.g != 0.0 or pixel.b != 0.0:
					nonblack_rgb_pixels += 1
		_metrics["image_nonblack_rgb_pixels"] = nonblack_rgb_pixels
		if not _check(nonblack_rgb_pixels > 0 and nonblack_rgb_pixels < 64 * 64, "Actual target must contain scene RGB signal and black background"):
			return
		# Keep the complete perspective samples and image above. The same real
		# World3D then takes an orthographic view on the relative path (PR-9).
		var ortho_proved := await _check_orthographic_relative(camera, rd, sample, deadline)
		if not ortho_proved:
			return
		# PR-9 negative control (test builds only): GS_HLOD_ORTHO_REFUSAL_CONTROL=1 restores the old refusal of the
		# orthographic view, and the same frames must then draw no world splat (PR-11a-1). Proves the check above can fail.
		var control_proved := await _check_orthographic_refusal_control(rd, deadline)
		if not control_proved:
			return
		# The main-view and orthographic phases above are bound by `deadline`; each publication step binds its own.
		var transitions_proved := await _run_publication_and_lod_proof(camera)
		if not transitions_proved:
			return
		# PR1b: the world and 8 moving node instances in one frame (own wall-clock bound, WI_TIMEOUT_MSEC per mode).
		var world_instances_proved := await _run_world_plus_instances_proof()
		if not world_instances_proved:
			return
		if not await _run_streamed_wind_proof():
			return
		# One-route PR-4: an object behind the camera shadows the visible floor from the light-view list (own bound).
		if not await _run_light_view_object_proof():
			return
		# One-route PR-5b: a world occluder behind the camera shadows the visible floor from each cascade's own light-view
		# world cut; a fast camera at a cascade edge misses no caster; eviction under pressure spares every owner (own bound).
		if not await _run_light_view_world_proof():
			return
		# One-route PR-8: a world placed by a rigid node transform renders on the HLOD route (own wall-clock bound).
		if not await _run_world_transform_proof():
			return
		# PR-8 review: a world off the HLOD route keeps its culling bounds at its authored payload (own bound).
		if not await _run_world_canonical_bounds_proof():
			return
		# One-route PR-6 (OD-1): a resident world without a tree draws on the HLOD route through its in-core tree (own bound).
		if not await _run_resident_auto_tree_proof():
			return
		# PR-11a-1: a whole-tree world's refused view draws no world splat (path (c) is gone), loudly (own bound per phase).
		if not await _run_resident_refusal_proof():
			return
		# Splat shadow casters (#1095, #1163): the same route casts into Godot's directional shadow map (own wall-clock bound).
		# Both world kinds: a streamed (paged) world idles its bundle at the end of every frame and draws its objects alone
		# while its cut loads, and must cast all the same.
		# A7b (#1593): and a quantized world (per-chunk quantization on, process-wide, test builds only) casts the same.
		for sc_mode in ["whole", "paged", "quantized"]:
			var previous_quantization := false
			if sc_mode == "quantized":
				# Resolved at run time: the binding exists only in TESTS_ENABLED binaries.
				if not _check(ClassDB.class_has_method("GaussianSplatRenderer", "test_set_per_chunk_quantization"), "shadow casters (quantized): GaussianSplatRenderer.test_set_per_chunk_quantization missing (a TESTS_ENABLED binary is required)"):
					return
				previous_quantization = bool(ClassDB.class_call_static("GaussianSplatRenderer", "test_set_per_chunk_quantization", true))
			var shadow_casters_proved := await _run_shadow_caster_proof(sc_mode)
			if sc_mode == "quantized":
				ClassDB.class_call_static("GaussianSplatRenderer", "test_set_per_chunk_quantization", previous_quantization)
			if not shadow_casters_proved:
				return
		var idle_casters_proved := await _run_shadow_caster_idle_world_proof()
		if not idle_casters_proved:
			return
		var shadow_receivers_proved := await _run_shadow_receiver_proof()
		if not shadow_receivers_proved:
			return
		# #1545: a contract rebuild pending at the shadow-row latch is committed, never latched over (own bound).
		if not await _run_shadow_latch_commit_proof():
			return
		_metrics["hlod_main_view_proof_status"] = "passed"
		_emit_metrics()
		_report.emit_pass()
		_cleanup()
		quit(0)
		return
	_fail("No two consecutive admitted main-view frames within deadline; last reason: %s" % _metrics.get("last_hlod_reason", "renderer unavailable"))


# W-S: runs in the existing streaming-gpu-ci main-view scenario. Exact raw viewport bytes,
# fixed pose, TAA/MSAA disabled. Readiness is a condition with a wall-clock deadline.
func _wind_capture(node: GaussianSplatWorld3D, deadline: int) -> Image:
	var previous_frame := -1
	while Time.get_ticks_msec() < deadline:
		await RenderingServer.frame_post_draw
		if Time.get_ticks_msec() >= deadline:
			break
		var renderer := node.get_renderer()
		if renderer == null:
			previous_frame = -1
			continue
		var stats := renderer.get_render_stats()
		if str(stats.get("hlod_reason", "")) != "active" or not renderer.has_rendered_content():
			previous_frame = -1
			continue
		if not _check(stats.has("hlod_streaming") and bool(stats["hlod_streaming"]), "W-S capture did not use the streamed HLOD route"):
			return null
		var frame := int(stats.get("frame_count", -1))
		if previous_frame >= 0 and frame == previous_frame + 1:
			return get_root().get_texture().get_image()
		previous_frame = frame
	_fail("W-S: streamed wind capture never became ready before deadline")
	return null


func _run_streamed_wind_proof() -> bool:
	# The proof renders at 128x128. Restore the root size so later sections (shadow casters, WI_SIZE) capture
	# at the size they expect, on every exit path.
	var previous_size := get_root().size
	var ok: bool = await _run_streamed_wind_proof_body()
	get_root().size = previous_size
	await process_frame
	return ok


func _run_streamed_wind_proof_body() -> bool:
	_cleanup()
	await process_frame
	get_root().size = Vector2i(128, 128)
	var data := GaussianData.new()
	data.resize(2)
	data.set_positions(PackedVector3Array([Vector3(-0.35, 0.0, -4.0), Vector3(0.35, 0.0, -4.0)]))
	data.set_scales(PackedVector3Array([Vector3(0.12, 0.12, 0.12), Vector3(0.12, 0.12, 0.12)]))
	var rotations: Array[Quaternion] = [Quaternion(), Quaternion()]
	data.set_rotations(rotations)
	data.set_opacities(PackedFloat32Array([0.6, 0.6]))
	var colour := _wi_dc(Color(0.1, 0.9, 0.2))
	var sh := PackedFloat32Array()
	sh.append_array(colour)
	sh.append_array(colour)
	data.set_spherical_harmonics(sh)
	var world := GaussianSplatWorld.new()
	world.gaussian_data = data
	if not _check(world.bake_hlod() == OK, "W-S bake failed"):
		return false
	var path := _world_path("hlod_wind")
	if not _check(world.save_hlod_paged(path) == OK, "W-S paged save failed"):
		return false
	world = ResourceLoader.load(path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE)
	if not _check(world != null and world.has_hlod_paged_source(), "W-S paged source missing"):
		return false
	_scene = Node3D.new()
	get_root().add_child(_scene)
	var camera := Camera3D.new()
	camera.fov = 70.0
	_scene.add_child(camera)
	camera.make_current()
	_node = GaussianSplatWorld3D.new()
	_node.set_auto_apply_on_ready(false)
	_node.world = world
	_scene.add_child(_node)
	_node.apply_world()
	var deadline := Time.get_ticks_msec() + TIMEOUT_MSEC
	var prefix := "rendering/gaussian_splatting/animation/"
	var settings := {"wind_strength": 0.8, "wind_frequency": 5.0, "wind_enabled": false,
		"wind_direction_x": 1.0, "wind_direction_y": 0.0, "wind_direction_z": 0.0,
		"wind_spatial_frequency": 0.1, "wind_time_scale": 1.0}
	var previous_settings: Dictionary = {}
	for key in settings:
		previous_settings[key] = ProjectSettings.get_setting(prefix + key)
		ProjectSettings.set_setting(prefix + key, settings[key])
	ProjectSettings.emit_signal("settings_changed")
	var off := await _wind_capture(_node, deadline)
	if off == null:
		return false
	var off_signal := false
	for y in range(off.get_height()):
		for x in range(off.get_width()):
			var pixel := off.get_pixel(x, y)
			off_signal = off_signal or pixel.r > 0.0 or pixel.g > 0.0 or pixel.b > 0.0
	if not _check(off_signal, "W-S OFF comparison has no rendered scene signal"):
		return false
	_node.wind_mode = GaussianSplatWorld3D.WIND_MODE_ON
	var opted_off := await _wind_capture(_node, deadline)
	if opted_off == null or not _check(off.get_data() == opted_off.get_data(), "W-S wind_off_identical: opted-in/OFF differs from undeformed pose"):
		return false
	ProjectSettings.set_setting(prefix + "wind_enabled", true)
	_node.wind_mode = GaussianSplatWorld3D.WIND_MODE_AUTO
	ProjectSettings.emit_signal("settings_changed")
	var legacy := await _wind_capture(_node, deadline)
	if legacy == null or not _check(off.get_data() == legacy.get_data(), "W-S legacy_static: O4 world swayed without opt-in"):
		return false
	_node.wind_mode = GaussianSplatWorld3D.WIND_MODE_OFF
	var explicit_off := await _wind_capture(_node, deadline)
	if explicit_off == null or not _check(off.get_data() == explicit_off.get_data(), "W-F OFF world swayed under active project wind"):
		return false
	_node.wind_mode = GaussianSplatWorld3D.WIND_MODE_ON
	var first := await _wind_capture(_node, deadline)
	if first == null:
		return false
	var wind_on_moved := false
	while Time.get_ticks_msec() < deadline:
		var current := await _wind_capture(_node, deadline)
		if current == null:
			return false
		if current.get_data() != first.get_data():
			wind_on_moved = true
			break
	if not _check(wind_on_moved and Time.get_ticks_msec() < deadline, "W-S opted-in streamed wind produced no moving image"):
		return false
	if not _check(world.has_hlod_paged_source(), "W-S wind materialised the paged source"):
		return false
	# The rest bound is wholly outside the right plane. Wind can pull it into view.
	# FORCING: a TESTS_ENABLED run with GODOTGS_TEST_DISABLE_WIND_BOUND_INFLATION=1
	# retains this assertion and must fail: the CPU cut never admits the outside rest node.
	camera.position.x = -4.3
	deadline = Time.get_ticks_msec() + TIMEOUT_MSEC
	ProjectSettings.set_setting(prefix + "wind_strength", 4.0)
	ProjectSettings.emit_signal("settings_changed")
	var edge_visible := false
	while Time.get_ticks_msec() < deadline and not edge_visible:
		var edge := await _wind_capture(_node, deadline)
		if edge == null:
			return false
		for y in range(edge.get_height()):
			for x in range(edge.get_width()):
				var pixel := edge.get_pixel(x, y)
				if pixel.r > 0.0 or pixel.g > 0.0 or pixel.b > 0.0:
					edge_visible = true
	if not _check(edge_visible and Time.get_ticks_msec() < deadline, "W-S bound inflation lost the wind-displaced edge splats"):
		return false
	_metrics["streamed_wind"] = {"wind_off_identical": true, "legacy_static": true, "wind_on_moved": true, "inflated_edge_visible": true}
	for key in previous_settings:
		ProjectSettings.set_setting(prefix + key, previous_settings[key])
	ProjectSettings.emit_signal("settings_changed")
	_cleanup()
	await process_frame
	return true


# ---------------------------------------------------------------------------------------------------------------------
# PR1b (docs/architecture/adr-one-route-many-producers.md): the world and 8 moving GaussianSplatNode3D instances draw in
# one frame, one draw list and one depth sort, on a V4 paged world and on a whole-tree resident world. Fail-closed: every
# stat it reads must exist (a missing key is a failure), every frame is checked, and the first failure ends the scenario.
# A red wall at z = -10; instances 0-3 in front (z = -7), 4-7 behind (z = -13), then swapped. A front instance's centre
# pixel shows its own colour, a behind instance's centre pixel the wall's red: both verdicts flip on the swap. Moving
# nodes take the row re-upload path with 0 bundle rebuilds. A budget phase (the view's splat cap lowered) refuses whole
# objects with the counters moving, while the world keeps drawing.
const WI_WALL_Z := -10.0
const WI_FRONT_Z := -7.0
const WI_BEHIND_Z := -13.0
const WI_FRAMES := 60
const WI_INSTANCE_SPLATS := 1500
const WI_TIMEOUT_MSEC := 150_000
const WI_SIZE := Vector2i(256, 256)
const WI_COLORS := [Color(0, 1, 0), Color(0, 0.3, 1), Color(0, 1, 1), Color(0.1, 0.6, 1),
		Color(0, 1, 0.5), Color(0.2, 0.9, 0.2), Color(0.2, 0.2, 1), Color(0, 0.8, 0.8)]
const WI_FRAME_KEYS := ["hlod_reason", "hlod_world_draw_records", "hlod_instance_draw_records", "sort_dispatches_frame",
		"sort_dispatch_frame", "frame_count", "hlod_instance_refused_objects", "hlod_instance_admitted_objects",
		"hlod_instance_visible_objects", "hlod_bundle_builds", "hlod_instance_row_reuploads", "hlod_selected_splats",
		"hlod_instance_reserve_splats", "hlod_instance_reserve_refusal_frames", "hlod_last_refusal_reason",
		"hlod_overlap_capacity_records", "hlod_instance_overlap_growths"]
# Stationary frames after warm-up over which the overlap storage must not grow (Codex P1 on #1308: the objects' estimate
# was added on top of a storage already grown for it, so every stationary frame regrew it and rebuilt the sorter).
const WI_STATIONARY_FRAMES := 30


func _wi_dc(c: Color) -> PackedFloat32Array:
	var k := 0.28209479177387814
	return PackedFloat32Array([(c.r - 0.5) / k, (c.g - 0.5) / k, (c.b - 0.5) / k])


func _wi_wall(paged: bool) -> GaussianSplatWorld:
	var n := 160
	var data := GaussianData.new()
	data.resize(n * n)
	var pos := PackedVector3Array()
	var sc := PackedVector3Array()
	var rot: Array[Quaternion] = []
	var op := PackedFloat32Array()
	var sh := PackedFloat32Array()
	var red := _wi_dc(Color(1, 0, 0))
	for iy in range(n):
		for ix in range(n):
			pos.append(Vector3(-4.0 + 8.0 * (ix + 0.5) / n, -4.0 + 8.0 * (iy + 0.5) / n, WI_WALL_Z))
			sc.append(Vector3(0.06, 0.06, 0.02))
			rot.append(Quaternion())
			op.append(0.97)
			sh.append_array(red)
	data.set_positions(pos)
	data.set_scales(sc)
	data.set_rotations(rot)
	data.set_opacities(op)
	data.set_spherical_harmonics(sh)
	var w := GaussianSplatWorld.new()
	w.gaussian_data = data
	if w.bake_hlod() != OK or not w.has_hlod_tree():
		return null
	if not paged:
		return w
	var path := _world_path("hlod_world_instances")
	if w.save_hlod_paged(path) != OK:
		return null
	var loaded: GaussianSplatWorld = ResourceLoader.load(path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE)
	return loaded if loaded != null and loaded.has_hlod_paged_source() else null


func _wi_ball(c: Color, p_seed: int) -> GaussianSplatAsset:
	var rng := RandomNumberGenerator.new()
	rng.seed = p_seed
	var a := GaussianSplatAsset.new()
	a.set_splat_count(WI_INSTANCE_SPLATS)
	var p := PackedFloat32Array()
	var s := PackedFloat32Array()
	var r := PackedFloat32Array()
	var dc := PackedFloat32Array()
	var o := PackedFloat32Array()
	var d := _wi_dc(c)
	for i in range(WI_INSTANCE_SPLATS):
		var v := Vector3(rng.randf_range(-1, 1), rng.randf_range(-1, 1), rng.randf_range(-1, 1))
		if v.length() > 1.0:
			v = v.normalized()
		v *= 0.35
		p.append_array(PackedFloat32Array([v.x, v.y, v.z]))
		s.append_array(PackedFloat32Array([0.09, 0.09, 0.09]))
		r.append_array(PackedFloat32Array([0.0, 0.0, 0.0, 1.0]))
		dc.append_array(d)
		o.append(6.0)
	a.set_positions(p)
	a.set_scales(s)
	a.set_rotations(r)
	a.set_sh_dc_coefficients(dc)
	a.set_opacity_logits(o)
	return a


func _wi_classify(c: Color) -> String:
	if c.r > 0.45 and c.g < 0.3 and c.b < 0.3:
		return "wall"
	if c.r < 0.35 and max(c.g, c.b) > 0.35:
		return "instance"
	if c.r < 0.08 and c.g < 0.08 and c.b < 0.08:
		return "background"
	return "other"


func _wi_stats(renderer: GaussianSplatRenderer, what: String) -> Dictionary:
	var stats := renderer.get_render_stats()
	for key in WI_FRAME_KEYS:
		if not _check(stats.has(key), "%s: missing renderer field %s" % [what, key]):
			return {}
	return stats


func _wi_place(nodes: Array, base: Array, t: float, swapped: bool) -> void:
	for i in range(nodes.size()):
		var front := (i < 4) != swapped
		var bp: Vector3 = base[i]
		nodes[i].position = Vector3(bp.x + 0.25 * sin(t * 2.0 + i), bp.y + 0.15 * cos(t * 1.7 + i), WI_FRONT_Z if front else WI_BEHIND_Z)


func _wi_run_mode(mode: String) -> bool:
	var deadline := Time.get_ticks_msec() + WI_TIMEOUT_MSEC
	var world := _wi_wall(mode.ends_with("paged"))
	if not _check(world != null, "%s: wall world bake/load failed" % mode):
		return false
	var scene := Node3D.new()
	get_root().add_child(scene)
	_scene = scene
	var camera := Camera3D.new()
	camera.fov = 60.0
	camera.near = 0.1
	camera.far = 100.0
	scene.add_child(camera)
	camera.make_current()
	var world_node := GaussianSplatWorld3D.new()
	world_node.set_auto_apply_on_ready(false)
	world_node.world = world
	world_node.set_hlod_tau_px(0.5)
	scene.add_child(world_node)
	world_node.apply_world()
	var nodes: Array = []
	var base: Array = []
	var xs := [-2.6, -0.9, 0.9, 2.6]
	for i in range(8):
		var n := GaussianSplatNode3D.new()
		n.set_splat_asset(_wi_ball(WI_COLORS[i], 100 + i))
		var bp := Vector3(xs[i % 4], 1.4 if i < 4 else -1.4, WI_FRONT_Z if i < 4 else WI_BEHIND_Z)
		n.position = bp
		base.append(bp)
		scene.add_child(n)
		nodes.append(n)
	# Warm-up: pump frames (wall clock bound) until the route is active with both producers drawing.
	var renderer: GaussianSplatRenderer = null
	var stable := 0
	var last := {}
	while Time.get_ticks_msec() < deadline and stable < 10:
		await RenderingServer.frame_post_draw
		# The deadline binds the pass: a frame that ended past it is not an observation (tests/AGENTS.md).
		if not _check(Time.get_ticks_msec() < deadline, "%s: warm-up exceeded its deadline (stable=%d)" % [mode, stable]):
			return false
		renderer = world_node.get_renderer()
		if renderer == null:
			continue
		last = renderer.get_render_stats()
		if str(last.get("hlod_reason", "")) == "active" and int(last.get("hlod_world_draw_records", 0)) > 0 and int(last.get("hlod_instance_draw_records", 0)) > 0:
			stable += 1
		else:
			stable = 0
	if not _check(stable >= 10, "%s: world + instances never became active together (reason=%s, world_records=%s, instance_records=%s)" % [mode, last.get("hlod_reason", "MISSING"), last.get("hlod_world_draw_records", "MISSING"), last.get("hlod_instance_draw_records", "MISSING")]):
		return false
	var start := _wi_stats(renderer, mode)
	if start.is_empty():
		return false
	var builds_before := int(start["hlod_bundle_builds"])
	var summary := {"mode": mode, "start": start}
	# Stationary phase: nothing moves, so the shared overlap storage must hold still. The objects' record estimate is
	# held next to the world's need once; it is never added again on top of the storage already grown for it.
	var growths_before := int(start["hlod_instance_overlap_growths"])
	var capacity_before := int(start["hlod_overlap_capacity_records"])
	if not _check(growths_before >= 1 and capacity_before > 0, "%s: the objects' estimate never grew the overlap storage (growths=%d capacity=%d)" % [mode, growths_before, capacity_before]):
		return false
	for f in range(WI_STATIONARY_FRAMES):
		await RenderingServer.frame_post_draw
		if not _check(Time.get_ticks_msec() < deadline, "%s: stationary phase exceeded its deadline" % mode):
			return false
		var what := "%s stationary frame %d" % [mode, f]
		var st := _wi_stats(renderer, what)
		if st.is_empty():
			return false
		if not _check(str(st["hlod_reason"]) == "active" and int(st["hlod_instance_draw_records"]) == 8 and int(st["hlod_world_draw_records"]) > 0, "%s: reason=%s world=%s instance=%s" % [what, st["hlod_reason"], st["hlod_world_draw_records"], st["hlod_instance_draw_records"]]):
			return false
		if not _check(int(st["hlod_instance_overlap_growths"]) == growths_before and int(st["hlod_overlap_capacity_records"]) == capacity_before, "%s: the overlap storage grew with unchanged content (growths %d -> %s, capacity %d -> %s)" % [what, growths_before, st["hlod_instance_overlap_growths"], capacity_before, st["hlod_overlap_capacity_records"]]):
			return false
	var stationary := _wi_stats(renderer, mode)
	if stationary.is_empty():
		return false
	summary["after_stationary"] = stationary
	builds_before = int(stationary["hlod_bundle_builds"])
	var reuploads_before := int(stationary["hlod_instance_row_reuploads"])
	# Phases A (0-3 in front) and B (swapped): transform-only motion every frame.
	for phase in ["A", "B"]:
		var swapped: bool = phase == "B"
		var t := 0.0
		for f in range(WI_FRAMES):
			t += 1.0 / 60.0
			_wi_place(nodes, base, t, swapped)
			await RenderingServer.frame_post_draw
			await RenderingServer.frame_post_draw
			if not _check(Time.get_ticks_msec() < deadline, "%s: proof exceeded its deadline" % mode):
				return false
			var what := "%s %s frame %d" % [mode, phase, f]
			var st := _wi_stats(renderer, what)
			if st.is_empty():
				return false
			if not _check(str(st["hlod_reason"]) == "active", "%s: hlod_reason=%s" % [what, st["hlod_reason"]]):
				return false
			if not _check(int(st["hlod_world_draw_records"]) > 0 and int(st["hlod_instance_draw_records"]) == 8, "%s: world=%s instance=%s draw records" % [what, st["hlod_world_draw_records"], st["hlod_instance_draw_records"]]):
				return false
			if not _check(int(st["hlod_instance_admitted_objects"]) == 8 and int(st["hlod_instance_refused_objects"]) == 0, "%s: admitted=%s refused=%s" % [what, st["hlod_instance_admitted_objects"], st["hlod_instance_refused_objects"]]):
				return false
			if not _check(int(st["sort_dispatches_frame"]) == 1 and int(st["sort_dispatch_frame"]) == int(st["frame_count"]) - 1, "%s: %s sorts in frame %s (frame_count %s)" % [what, st["sort_dispatches_frame"], st["sort_dispatch_frame"], st["frame_count"]]):
				return false
			for key in st:
				var v := str(st[key])
				if not _check(not ("not_exclusive" in v or "not_exclusive" in str(key) or "identity_shim" in v), "%s: %s=%s" % [what, key, v]):
					return false
			if not _check(int(st["hlod_bundle_builds"]) == builds_before, "%s: moving nodes rebuilt the bundle (%d -> %s)" % [what, builds_before, st["hlod_bundle_builds"]]):
				return false
			var img := get_root().get_texture().get_image()
			if not _check(img != null and img.get_size() == WI_SIZE, "%s: viewport capture missing" % what):
				return false
			for i in range(8):
				var front := (i < 4) != swapped
				var px := camera.unproject_position(nodes[i].global_position)
				var c := img.get_pixelv(Vector2i(int(px.x), int(px.y)))
				var cls := _wi_classify(c)
				if not _check(cls == ("instance" if front else "wall"), "%s: node %d (%s) pixel %s is %s %s" % [what, i, "front" if front else "behind", px, cls, c]):
					return false
			if not _check(_wi_classify(img.get_pixel(3, 3)) == "background", "%s: background control is %s" % [what, img.get_pixel(3, 3)]):
				return false
			if not _check(_wi_classify(img.get_pixel(WI_SIZE.x / 2, WI_SIZE.y / 2)) == "wall", "%s: wall control is %s" % [what, img.get_pixel(WI_SIZE.x / 2, WI_SIZE.y / 2)]):
				return false
		var path := "user://hlod_world_instances_%s_%s.png" % [mode, phase]
		if not _check(get_root().get_texture().get_image().save_png(path) == OK, "%s: cannot preserve the %s capture" % [mode, phase]):
			return false
		summary["image_" + phase] = ProjectSettings.globalize_path(path)
	var moved := _wi_stats(renderer, mode)
	if moved.is_empty():
		return false
	if not _check(int(moved["hlod_instance_row_reuploads"]) >= reuploads_before + 2 * WI_FRAMES, "%s: moving nodes did not take the row re-upload path (%d -> %s)" % [mode, reuploads_before, moved["hlod_instance_row_reuploads"]]):
		return false
	summary["after_motion"] = moved
	# Budget phase: the view's splat cap lowered so it holds only some of the 8 objects (half of it would hold 3; the
	# objects' share is the cap minus the world's coarsest cut). The rest are refused whole, the counters move, the world
	# keeps drawing within the caps minus the reserve.
	var cap := WI_INSTANCE_SPLATS * 6 + 10
	var refusal_frames_before := int(moved["hlod_instance_reserve_refusal_frames"])
	for n in nodes:
		n.set("quality/preset", 3) # Custom: otherwise the preset re-derives max_splat_count.
		n.set_max_splat_count(cap)
	world_node.set_max_splat_count(cap)
	var refused_seen := 0
	var budget := {}
	while Time.get_ticks_msec() < deadline and refused_seen < 20:
		_wi_place(nodes, base, 0.0, false)
		await RenderingServer.frame_post_draw
		# The deadline binds the pass: an observation from a frame that ended past it is a failure, not a count.
		if not _check(Time.get_ticks_msec() < deadline, "%s: budget phase exceeded its deadline (refused_seen=%d)" % [mode, refused_seen]):
			return false
		var st := renderer.get_render_stats()
		if str(st.get("hlod_reason", "")) == "active" and int(st.get("hlod_instance_refused_objects", 0)) > 0:
			refused_seen += 1
			budget = st
	if not _check(refused_seen >= 20 and not budget.is_empty(), "%s: the budget phase never refused an object" % mode):
		return false
	for key in WI_FRAME_KEYS:
		if not _check(budget.has(key), "%s budget: missing renderer field %s" % [mode, key]):
			return false
	# PR-11a-3c2 (plan section 2.2, C-M5): objects first, the world's validated coarsest cut as the floor. The objects get
	# cap - world_min, not half of the cap; the wall's coarsest cut is far below half, so more than 3 objects fit.
	if not _check(budget.has("hlod_world_min_splats"), "%s budget: missing renderer field hlod_world_min_splats" % mode):
		return false
	var world_min := int(budget["hlod_world_min_splats"])
	if not _check(world_min > 0 and world_min < cap / 2 - WI_INSTANCE_SPLATS, "%s budget: the world's validated coarsest cut is %d (expected known and below half the cap minus one object)" % [mode, world_min]):
		return false
	var fit := mini(8, (cap - world_min) / WI_INSTANCE_SPLATS)
	summary["budget_world_min_splats"] = world_min
	summary["budget_objects_fit"] = fit
	if not _check(fit > 3 and fit < 8 and int(budget["hlod_instance_admitted_objects"]) == fit and int(budget["hlod_instance_refused_objects"]) == 8 - fit and int(budget["hlod_instance_draw_records"]) == fit, "%s budget: admitted=%s refused=%s instance records=%s (expected %d/%d/%d from cap %d minus the world's cut %d)" % [mode, budget["hlod_instance_admitted_objects"], budget["hlod_instance_refused_objects"], budget["hlod_instance_draw_records"], fit, 8 - fit, fit, cap, world_min]):
		return false
	if not _check(int(budget["hlod_instance_reserve_refusal_frames"]) >= refusal_frames_before + 20, "%s budget: refusal-frame counter did not count" % mode):
		return false
	if not _check(int(budget["hlod_world_draw_records"]) > 0 and int(budget["hlod_selected_splats"]) > 0, "%s budget: the world stopped drawing" % mode):
		return false
	if not _check(int(budget["hlod_instance_reserve_splats"]) <= cap - world_min and int(budget["hlod_selected_splats"]) <= cap - int(budget["hlod_instance_reserve_splats"]), "%s budget: reserve %s / world %s exceed the caps" % [mode, budget["hlod_instance_reserve_splats"], budget["hlod_selected_splats"]]):
		return false
	if not _check(int(budget["sort_dispatches_frame"]) == 1, "%s budget: %s sorts" % [mode, budget["sort_dispatches_frame"]]):
		return false
	summary["budget"] = budget
	_metrics["world_instances_" + mode] = summary
	_scene = null
	scene.queue_free()
	await RenderingServer.frame_post_draw
	await RenderingServer.frame_post_draw
	return true


func _run_world_plus_instances_proof() -> bool:
	# The earlier proof's scene is done: replace it (its renderer and route are released with it).
	if _scene != null:
		_scene.queue_free()
	_scene = null
	_node = null
	_renderer = null
	await RenderingServer.frame_post_draw
	await RenderingServer.frame_post_draw
	get_root().size = WI_SIZE
	for mode in ["paged", "whole"]:
		var proved := await _wi_run_mode(mode)
		if not proved:
			return false
	return await _wi_run_ortho_view()


# Pumps frames until the world node's renderer reports the HLOD route active with world draws for 5 consecutive frames.
# The deadline binds the pass (tests/AGENTS.md): a frame that ended past it is a failure, not an observation. {} on failure.
func _wi_wait_hlod_active(world_node: GaussianSplatWorld3D, deadline: int, what: String) -> Dictionary:
	var st := {}
	var stable := 0
	while Time.get_ticks_msec() < deadline and stable < 5:
		await RenderingServer.frame_post_draw
		if not _check(Time.get_ticks_msec() < deadline, "%s: exceeded its deadline before the HLOD route was active (stable=%d)" % [what, stable]):
			return {}
		var renderer := world_node.get_renderer()
		if renderer == null:
			stable = 0
			continue
		st = renderer.get_render_stats()
		stable = stable + 1 if str(st.get("hlod_reason", "")) == "active" and int(st.get("hlod_world_draw_records", 0)) > 0 else 0
	if not _check(stable >= 5, "%s: the paged world never became active in perspective (reason=%s)" % [what, st.get("hlod_reason", "MISSING")]):
		return {}
	if not _check(st.has("sorted_splats"), "%s: missing renderer field sorted_splats" % what):
		return {}
	return st


# Pumps frames in the orthographic view until 10 consecutive frames show the paged world drawn on its HLOD route (one-route
# PR-9: the orthographic view takes the relative cut): the reason active, world draw records, the world still paged (nothing loaded into memory) and the wall at the centre pixel. The deadline binds the
# pass. {} on failure.
func _wi_wait_ortho_view(world_node: GaussianSplatWorld3D, world: GaussianSplatWorld, deadline: int, what: String) -> Dictionary:
	var drawn := 0
	var last := {}
	var cls_center := ""
	while Time.get_ticks_msec() < deadline and drawn < 10:
		await RenderingServer.frame_post_draw
		if not _check(Time.get_ticks_msec() < deadline, "%s: exceeded its deadline before the orthographic view was drawn (drawn=%d)" % [what, drawn]):
			return {}
		if not _check(world.has_hlod_paged_source() and not world.has_resident_gaussian_data(), "%s: the orthographic view loaded the paged world into memory" % what):
			return {}
		var renderer := world_node.get_renderer()
		if renderer == null:
			drawn = 0
			continue
		last = renderer.get_render_stats()
		for key in ["hlod_reason", "hlod_refused_views", "hlod_world_draw_records"]:
			if not _check(last.has(key), "%s: missing renderer field %s" % [what, key]):
				return {}
		cls_center = _wi_classify(get_root().get_texture().get_image().get_pixel(WI_SIZE.x / 2, WI_SIZE.y / 2))
		var ok: bool = str(last["hlod_reason"]) == "active" and int(last["hlod_world_draw_records"]) > 0 and cls_center == "wall"
		drawn = drawn + 1 if ok else 0
	if not _check(drawn >= 10, "%s: the orthographic view never drew the paged world on its HLOD route (reason=%s refused_views=%s world_draw_records=%s centre=%s)" % [what, last.get("hlod_reason", "MISSING"), last.get("hlod_refused_views", "MISSING"), last.get("hlod_world_draw_records", "MISSING"), cls_center]):
		return {}
	return last


# MF-1 (production review 2026-11-25; ADR beyond-VRAM I-8) and one-route PR-9. A paged world has no canonical copy. An
# orthographic main view used to be refused by the route (no world splats, loudly); since PR-9 it takes the relative cut
# like a perspective view, so it draws the paged world, still paged (never loaded into memory). The
# perspective view after it and a replacement paged world on the same node and renderer behave the same. No nodes: on the
# canonical routes the world row is dropped when nodes exist (follow-up F1).
func _wi_run_ortho_view() -> bool:
	var deadline := Time.get_ticks_msec() + WI_TIMEOUT_MSEC
	var world := _wi_wall(true)
	if not _check(world != null, "ortho: paged wall load failed"):
		return false
	var scene := Node3D.new()
	get_root().add_child(scene)
	_scene = scene
	var camera := Camera3D.new()
	camera.fov = 60.0
	camera.near = 0.1
	camera.far = 100.0
	scene.add_child(camera)
	camera.make_current()
	var world_node := GaussianSplatWorld3D.new()
	world_node.set_auto_apply_on_ready(false)
	world_node.world = world
	world_node.set_hlod_tau_px(0.5)
	scene.add_child(world_node)
	world_node.apply_world()
	var st := await _wi_wait_hlod_active(world_node, deadline, "ortho")
	if st.is_empty():
		return false
	if not _check(st.has("hlod_refused_views"), "ortho: missing renderer field hlod_refused_views"):
		return false
	var summary := {"perspective": st.duplicate()}
	camera.set_orthogonal(12.0, 0.1, 100.0)
	var last := await _wi_wait_ortho_view(world_node, world, deadline, "ortho")
	if last.is_empty():
		return false
	var path := "user://hlod_world_instances_ortho_relative.png"
	if not _check(get_root().get_texture().get_image().save_png(path) == OK, "ortho: cannot preserve the capture"):
		return false
	summary["ortho_relative"] = last.duplicate()
	summary["image_ortho"] = ProjectSettings.globalize_path(path)
	# Not sticky: perspective again, the world takes the HLOD route again, still paged.
	camera.set_perspective(60.0, 0.1, 100.0)
	var after := await _wi_wait_hlod_active(world_node, deadline, "ortho perspective again")
	if after.is_empty():
		return false
	if not _check(world.has_hlod_paged_source() and not world.has_resident_gaussian_data() \
			and _wi_classify(get_root().get_texture().get_image().get_pixel(WI_SIZE.x / 2, WI_SIZE.y / 2)) == "wall", "ortho: perspective after the orthographic view is not the paged HLOD route (paged=%s)" % [world.has_hlod_paged_source()]):
		return false
	summary["perspective_after"] = after.duplicate()
	# A replacement paged world on the same node (set_world() applies it): it takes the HLOD route, in perspective.
	var replacement := _wi_wall(true)
	if not _check(replacement != null, "ortho replacement: paged wall load failed"):
		return false
	world_node.world = replacement
	var replaced := await _wi_wait_hlod_active(world_node, deadline, "ortho replacement")
	if replaced.is_empty():
		return false
	if not _check(replacement.has_hlod_paged_source(), "ortho replacement: not paged in perspective (paged=%s)" % [replacement.has_hlod_paged_source()]):
		return false
	summary["replacement_perspective"] = replaced.duplicate()
	# A second orthographic view after the replacement draws the replacement the same way.
	camera.set_orthogonal(12.0, 0.1, 100.0)
	var again := await _wi_wait_ortho_view(world_node, replacement, deadline, "ortho replacement")
	if again.is_empty():
		return false
	summary["replacement_ortho_relative"] = again.duplicate()
	if not _check(Time.get_ticks_msec() < deadline, "ortho: proof completed after its deadline"):
		return false
	_metrics["world_ortho_relative"] = summary
	_scene = null
	scene.queue_free()
	await RenderingServer.frame_post_draw
	await RenderingServer.frame_post_draw
	return true


# ---------------------------------------------------------------------------------------------------------------------
# Splat shadow casters (#1095, #1163; renderer/hlod_shadow_caster_plan.h). The HLOD route's world and a moving node
# instance cast into Godot's directional shadow map, and a mesh floor receives it. A world slab and a node ball hang
# 2.5 m above a white PlaneMesh under a slanted DirectionalLight3D (shadows on). Phases, every frame checked:
#   control  - cast_shadow off on the world and the node: no caster pass runs for the frame, the floor ROIs are lit;
#   cast     - both cast: each ROI under a blocker is darker than its control by SC_MAX_RATIO or more, a lit reference ROI
#              is unchanged, shadow_casters_rastered > 0 in this very frame (shadow_caster_frame == frame_count - 1);
#   row_off  - only the node's cast_shadow off: its shadow is gone, the world's stays, exactly its splats fewer are drawn;
#   world_off - only the world's cast_shadow off (the node casts, so the shared renderer still gets a shadow pass): the
#              world's shadow is gone, the node's stays, exactly the node's splats are drawn (Codex P2 on #1316);
#   faded    - both cast, the node faded to opacity SC_FADED_OPACITY (peak alpha below the caster threshold, as drawn): its
#              shadow is gone, the world's stays (Codex P2 on #1316: the caster ignored the instance opacity);
#   world_faded - both cast, the node back at opacity 1, the world node faded to SC_FADED_OPACITY: its opacity is the
#              renderer-wide opacity_multiplier the colour raster applies to EVERY row (tile_binning.glsl), so both
#              shadows are gone while both rows stay in the caster set.
# The ROIs are where the light ray through each blocker's centre meets the floor; the camera sees them past the blockers.
const SC_TIMEOUT_MSEC := 120_000
const SC_FRAMES := 30
const SC_HEIGHT := 2.5
const SC_LIGHT_DIR := Vector3(0.6, -1.0, 0.0)
const SC_SLAB_CENTER := Vector3(-2.0, SC_HEIGHT, 0.0)
const SC_BALL_CENTER := Vector3(2.5, SC_HEIGHT, 0.0)
const SC_REFERENCE := Vector3(0.0, 0.0, 3.0)
const SC_MAX_RATIO := 0.6 # GS-COMBINED-1 S1-S4: receiver ROI luminance ratio <= 0.6.
const SC_GONE_RATIO := 0.9 # A shadow that is gone leaves its ROI within 10 % of the control.
const SC_ROI_HALF := 2 # 5 x 5 pixels.
# Node opacity of the faded phase: the ball's stored opacity (sigmoid(6) ~ 0.998) times this is ~0.1, below the 0.5
# caster threshold (renderer/hlod_shadow_caster_plan.h kAlphaThreshold) for every splat.
const SC_FADED_OPACITY := 0.1
# Per phase: [world casts, node casts] as the floor must show it.
const SC_PHASES := {"cast": [true, true], "row_off": [true, false], "world_off": [false, true], "faded": [true, false],
		"world_faded": [false, false]}
const SC_STAT_KEYS := ["frame_count", "hlod_reason", "hlod_world_draw_records", "hlod_instance_draw_records",
		"shadow_caster_frame", "shadow_casters_rastered", "shadow_caster_passes_cast", "shadow_caster_passes_refused",
		"shadow_caster_last_refusal", "shadow_caster_source", "shadow_caster_faces_proven_empty", "shadow_caster_quantized_passes"]
# A7b (#1593): the reason every quantized payload refused with before the quantized caster lift.
const SC_QUANTIZED_REFUSAL := "shadow_caster_quantized_payload_unsupported"


# S1 per light face (one-route ADR 12.7, PR-3): a cast pass reports only the splats its own view list submitted, and a
# cascade whose list holds only the placeholder is proven empty (0 casters). The per-pass count below is the frame's total
# over the cast passes that are NOT proven empty, and it must divide exactly: a face that saw only part of the casters
# leaves a remainder or changes the count, so the exact expectations of the callers still bind every non-empty face.
# -1 (with a failed check) when no cast pass is left to judge.
func _sc_casters_per_casting_pass(st: Dictionary, what: String) -> int:
	var casting := int(st["shadow_caster_passes_cast"]) - int(st["shadow_caster_faces_proven_empty"])
	if not _check(casting > 0 and int(st["shadow_caster_faces_proven_empty"]) >= 0, "%s: no cast pass that is not proven empty (passes cast %s, proven empty %s)" % [what, st["shadow_caster_passes_cast"], st["shadow_caster_faces_proven_empty"]]):
		return -1
	var total := int(st["shadow_casters_rastered"])
	if not _check(total % casting == 0, "%s: %d casters over %d non-empty cast passes do not divide: a face saw only part of the casters" % [what, total, casting]):
		return -1
	return total / casting


func _sc_slab(paged: bool) -> GaussianSplatWorld:
	var n := 64
	var data := GaussianData.new()
	data.resize(n * n)
	var pos := PackedVector3Array()
	var sc := PackedVector3Array()
	var rot: Array[Quaternion] = []
	var op := PackedFloat32Array()
	var sh := PackedFloat32Array()
	var grey := _wi_dc(Color(0.6, 0.6, 0.6))
	for iz in range(n):
		for ix in range(n):
			pos.append(SC_SLAB_CENTER + Vector3(-0.8 + 1.6 * (ix + 0.5) / n, 0.0, -0.8 + 1.6 * (iz + 0.5) / n))
			sc.append(Vector3(0.03, 0.01, 0.03))
			rot.append(Quaternion())
			op.append(0.97)
			sh.append_array(grey)
	data.set_positions(pos)
	data.set_scales(sc)
	data.set_rotations(rot)
	data.set_opacities(op)
	data.set_spherical_harmonics(sh)
	var w := GaussianSplatWorld.new()
	w.gaussian_data = data
	if w.bake_hlod() != OK or not w.has_hlod_tree():
		return null
	if not paged:
		return w
	var path := _world_path("hlod_shadow_casters")
	if w.save_hlod_paged(path) != OK:
		return null
	var loaded: GaussianSplatWorld = ResourceLoader.load(path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE)
	return loaded if loaded != null and loaded.has_hlod_paged_source() else null


func _sc_floor_point(center: Vector3) -> Vector3:
	var d := SC_LIGHT_DIR.normalized()
	return center + d * (center.y / -d.y)


func _sc_roi(img: Image, px: Vector2) -> float:
	var sum := 0.0
	var count := 0
	for dy in range(-SC_ROI_HALF, SC_ROI_HALF + 1):
		for dx in range(-SC_ROI_HALF, SC_ROI_HALF + 1):
			var p := Vector2i(int(px.x) + dx, int(px.y) + dy)
			if p.x < 0 or p.y < 0 or p.x >= img.get_width() or p.y >= img.get_height():
				return -1.0
			sum += img.get_pixelv(p).get_luminance()
			count += 1
	return sum / count


func _sc_stats(renderer: GaussianSplatRenderer, what: String) -> Dictionary:
	var stats := renderer.get_render_stats()
	for key in SC_STAT_KEYS:
		if not _check(stats.has(key), "%s: missing renderer field %s" % [what, key]):
			return {}
	return stats


func _sc_sample(camera: Camera3D, what: String) -> Dictionary:
	var img := get_root().get_texture().get_image()
	if not _check(img != null and img.get_size() == WI_SIZE, "%s: viewport capture missing" % what):
		return {}
	var points := {"slab": _sc_floor_point(SC_SLAB_CENTER), "ball": _sc_floor_point(SC_BALL_CENTER), "reference": SC_REFERENCE}
	var out := {"image": img}
	for key in points:
		var lum := _sc_roi(img, camera.unproject_position(points[key]))
		if not _check(lum >= 0.0, "%s: %s ROI outside the target" % [what, key]):
			return {}
		out[key] = lum
	return out


func _sc_mean(samples: Array, key: String) -> float:
	var sum := 0.0
	for s in samples:
		sum += float(s[key])
	return sum / max(samples.size(), 1)


func _sc_save(img: Image, phase: String, summary: Dictionary) -> bool:
	var path := "user://hlod_shadow_casters_%s.png" % phase
	if not _check(img.save_png(path) == OK, "shadow casters: cannot preserve the %s capture" % phase):
		return false
	summary["image_" + phase] = ProjectSettings.globalize_path(path)
	return true


func _sc_route_active(st: Dictionary, what: String) -> bool:
	return _check(str(st["hlod_reason"]) == "active" and int(st["hlod_world_draw_records"]) > 0 and int(st["hlod_instance_draw_records"]) > 0,
			"%s: route not active with both producers (%s)" % [what, st["hlod_reason"]])


func _run_shadow_caster_proof(mode: String) -> bool:
	var deadline := Time.get_ticks_msec() + SC_TIMEOUT_MSEC
	var world := _sc_slab(mode == "paged")
	if not _check(world != null, "shadow casters (%s): slab world bake/load failed" % mode):
		return false
	var scene := Node3D.new()
	get_root().add_child(scene)
	_scene = scene
	var env := Environment.new()
	env.background_mode = Environment.BG_COLOR
	env.background_color = Color.BLACK
	env.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	env.ambient_light_color = Color.WHITE
	env.ambient_light_energy = 0.08
	var world_env := WorldEnvironment.new()
	world_env.environment = env
	scene.add_child(world_env)
	var camera := Camera3D.new()
	camera.fov = 60.0
	camera.near = 0.1
	camera.far = 100.0
	scene.add_child(camera)
	camera.look_at_from_position(Vector3(0.0, 10.0, 10.0), Vector3.ZERO, Vector3.UP)
	camera.make_current()
	var light := DirectionalLight3D.new()
	light.shadow_enabled = true
	light.light_energy = 0.5 # Keeps the lit floor below saturation, so a global darkening would show in the reference.
	light.directional_shadow_max_distance = 40.0
	scene.add_child(light)
	light.look_at_from_position(Vector3(0.0, 10.0, 0.0), Vector3(0.0, 10.0, 0.0) + SC_LIGHT_DIR.normalized(), Vector3.FORWARD)
	var floor_mesh := PlaneMesh.new()
	floor_mesh.size = Vector2(24.0, 24.0)
	var floor_material := StandardMaterial3D.new()
	floor_material.albedo_color = Color.WHITE
	floor_material.roughness = 1.0
	floor_mesh.material = floor_material
	var floor_node := MeshInstance3D.new()
	floor_node.mesh = floor_mesh
	floor_node.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	scene.add_child(floor_node)
	var world_node := GaussianSplatWorld3D.new()
	world_node.set_auto_apply_on_ready(false)
	world_node.world = world
	world_node.set_hlod_tau_px(0.5)
	world_node.set_cast_shadow(false)
	scene.add_child(world_node)
	world_node.apply_world()
	var ball := GaussianSplatNode3D.new()
	ball.set_splat_asset(_wi_ball(Color(0.2, 0.8, 0.2), 7))
	ball.set_cast_shadow(false)
	ball.position = SC_BALL_CENTER
	scene.add_child(ball)
	var summary := {}
	# Warm-up (wall clock bound): the route active with both producers drawing.
	var renderer: GaussianSplatRenderer = null
	var stable := 0
	var last := {}
	while Time.get_ticks_msec() < deadline and stable < 10:
		await RenderingServer.frame_post_draw
		renderer = world_node.get_renderer()
		if renderer == null:
			continue
		last = renderer.get_render_stats()
		if str(last.get("hlod_reason", "")) == "active" and int(last.get("hlod_world_draw_records", 0)) > 0 and int(last.get("hlod_instance_draw_records", 0)) > 0:
			stable += 1
		else:
			stable = 0
	if not _check(stable >= 10, "shadow casters (" + mode + "): world + instance never became active together (reason=%s)" % last.get("hlod_reason", "MISSING")):
		return false
	# Control: nothing casts. The node moves every frame (row re-upload path) in every phase.
	var control: Array = []
	for f in range(SC_FRAMES):
		ball.position = SC_BALL_CENTER + Vector3(0.0, 0.0, 0.02 * sin(f * 0.3))
		await RenderingServer.frame_post_draw
		var what := "shadow casters (%s) control frame %d" % [mode, f]
		if not _check(Time.get_ticks_msec() < deadline, "%s: deadline" % what):
			return false
		var sample := _sc_sample(camera, what)
		if sample.is_empty():
			return false
		var st := renderer.get_render_stats()
		if not _sc_route_active(st, what):
			return false
		# Absent on a binary without casters; there nothing can have cast either.
		if f >= 5 and st.has("shadow_caster_frame") and not _check(int(st["shadow_caster_frame"]) < int(st["frame_count"]) - 1, "%s: a caster pass ran although nothing casts" % what):
			return false
		control.append(sample)
	if not _sc_save(control[-1]["image"], mode + "_control", summary):
		return false
	var control_slab := _sc_mean(control, "slab")
	var control_ball := _sc_mean(control, "ball")
	var control_reference := _sc_mean(control, "reference")
	summary["control"] = {"slab": control_slab, "ball": control_ball, "reference": control_reference}
	if not _check(control_slab > 0.1 and control_ball > 0.1 and control_reference > 0.1 and control_reference < 0.95, "shadow casters (" + mode + "): the control floor is unlit or saturated (%s)" % summary["control"]):
		return false
	world_node.set_cast_shadow(true)
	ball.set_cast_shadow(true)
	var phases := {}
	for phase in SC_PHASES:
		if phase == "row_off":
			ball.set_cast_shadow(false)
		elif phase == "world_off":
			world_node.set_cast_shadow(false)
			ball.set_cast_shadow(true)
		elif phase == "faded":
			world_node.set_cast_shadow(true)
			ball.set_cast_shadow(true)
			ball.set_opacity(SC_FADED_OPACITY)
		elif phase == "world_faded":
			world_node.set_cast_shadow(true)
			ball.set_cast_shadow(true)
			ball.set_opacity(1.0)
			world_node.set_opacity(SC_FADED_OPACITY)
		var slab_casts: bool = SC_PHASES[phase][0]
		var ball_casts: bool = SC_PHASES[phase][1]
		# Pump (wall clock bound) until the new caster set is in effect; the frames below are each checked.
		var settle_frames := 0
		while Time.get_ticks_msec() < deadline and settle_frames < 10:
			await RenderingServer.frame_post_draw
			settle_frames += 1
		var samples: Array = []
		var casters_min := -1
		var casters_max := 0
		for f in range(SC_FRAMES):
			ball.position = SC_BALL_CENTER + Vector3(0.0, 0.0, 0.02 * sin(f * 0.3))
			await RenderingServer.frame_post_draw
			var what := "shadow casters (%s) %s frame %d" % [mode, phase, f]
			if not _check(Time.get_ticks_msec() < deadline, "%s: deadline" % what):
				return false
			# Pixels first: the receiver darkening is the property; the counters below name the pass that produced it.
			var sample := _sc_sample(camera, what)
			if sample.is_empty():
				return false
			var slab_ratio := float(sample["slab"]) / control_slab
			var ball_ratio := float(sample["ball"]) / control_ball
			var reference_ratio := float(sample["reference"]) / control_reference
			sample["slab_ratio"] = slab_ratio
			sample["ball_ratio"] = ball_ratio
			sample["reference_ratio"] = reference_ratio
			summary["last_" + phase + "_ratios"] = {"slab": slab_ratio, "ball": ball_ratio, "reference": reference_ratio}
			if f == 0 and not _sc_save(sample["image"], mode + "_" + phase + "_first", summary):
				return false
			if slab_casts:
				if not _check(slab_ratio <= SC_MAX_RATIO, "%s: the world slab casts no shadow on the mesh floor (ROI ratio %.3f > %.2f)" % [what, slab_ratio, SC_MAX_RATIO]):
					return false
			elif not _check(slab_ratio >= SC_GONE_RATIO, "%s: the world with cast_shadow off or faded below the threshold still casts (ROI ratio %.3f < %.2f)" % [what, slab_ratio, SC_GONE_RATIO]):
				return false
			if ball_casts:
				if not _check(ball_ratio <= SC_MAX_RATIO, "%s: the node instance casts no shadow on the mesh floor (ROI ratio %.3f > %.2f)" % [what, ball_ratio, SC_MAX_RATIO]):
					return false
			elif not _check(ball_ratio >= SC_GONE_RATIO, "%s: the node with cast_shadow off or faded below the threshold still casts (ROI ratio %.3f < %.2f)" % [what, ball_ratio, SC_GONE_RATIO]):
				return false
			if not _check(abs(reference_ratio - 1.0) <= 1.0 - SC_GONE_RATIO, "%s: the lit reference ROI changed (ratio %.3f): the darkening is not a local shadow" % [what, reference_ratio]):
				return false
			var st := _sc_stats(renderer, what)
			if st.is_empty():
				return false
			if not _sc_route_active(st, what):
				return false
			if not _check(int(st["shadow_caster_frame"]) == int(st["frame_count"]) - 1, "%s: no caster pass in this frame (shadow_caster_frame %s, frame_count %s)" % [what, st["shadow_caster_frame"], st["frame_count"]]):
				return false
			if not _check(int(st["shadow_casters_rastered"]) > 0 and int(st["shadow_caster_passes_cast"]) > 0, "%s: shadow_casters_rastered=%s passes=%s (last refusal %s)" % [what, st["shadow_casters_rastered"], st["shadow_caster_passes_cast"], st["shadow_caster_last_refusal"]]):
				return false
			if not _check(str(st["shadow_caster_source"]) == "hlod_light_view_demand", "%s: caster source %s" % [what, st["shadow_caster_source"]]):
				return false
			# N-c3-4 (PR-11a-3c3): in a frame that cast, the caster's own buffers are route-owned bytes in the route ledger (its
			# shadow_caster source); left out, the route would price its frames without them.
			var ledger_sources: Dictionary = st.get("hlod_route_live_bytes_by_source", {})
			if not _check(int(ledger_sources.get("shadow_caster", -1)) > 0, "%s: the route ledger holds no shadow caster bytes in a frame that cast (%s)" % [what, ledger_sources]):
				return false
			# A7b (#1593): a quantized world casts through the quantized payload (every cast pass read it) and never
			# refuses for it; the raw worlds never read one.
			if not _check(str(st["shadow_caster_last_refusal"]) != SC_QUANTIZED_REFUSAL, "%s: a pass refused the quantized payload (%s)" % [what, st["shadow_caster_last_refusal"]]):
				return false
			var expected_quantized_passes := int(st["shadow_caster_passes_cast"]) if mode == "quantized" else 0
			if not _check(int(st["shadow_caster_quantized_passes"]) == expected_quantized_passes, "%s: %s of %s cast passes read a quantized payload (expected %d)" % [what, st["shadow_caster_quantized_passes"], st["shadow_caster_passes_cast"], expected_quantized_passes]):
				return false
			var casters := _sc_casters_per_casting_pass(st, what)
			if casters < 0:
				return false
			casters_min = casters if casters_min < 0 else min(casters_min, casters)
			casters_max = max(casters_max, casters)
			sample.erase("image")
			sample["stats"] = st
			samples.append(sample)
		if not _sc_save(get_root().get_texture().get_image(), mode + "_" + phase, summary):
			return false
		phases[phase] = {"casters_per_pass_min": casters_min, "casters_per_pass_max": casters_max,
				"slab_ratio_mean": _sc_mean(samples, "slab_ratio"), "ball_ratio_mean": _sc_mean(samples, "ball_ratio"),
				"reference_ratio_mean": _sc_mean(samples, "reference_ratio"), "last_stats": samples[-1]["stats"]}
	summary["phases"] = phases
	_metrics["shadow_casters_" + mode] = summary
	# The node's row left the caster set: exactly its splats fewer per pass, and the same count every frame of a phase.
	if not _check(int(phases["cast"]["casters_per_pass_min"]) == int(phases["cast"]["casters_per_pass_max"]) and int(phases["row_off"]["casters_per_pass_min"]) == int(phases["row_off"]["casters_per_pass_max"]), "shadow casters (" + mode + "): the caster count per pass varied within a phase (%s)" % phases):
		return false
	if not _check(int(phases["row_off"]["casters_per_pass_max"]) + WI_INSTANCE_SPLATS == int(phases["cast"]["casters_per_pass_min"]), "shadow casters (" + mode + "): row off cast %s per pass, cast %s (expected %d fewer)" % [phases["row_off"]["casters_per_pass_max"], phases["cast"]["casters_per_pass_min"], WI_INSTANCE_SPLATS]):
		return false
	for phase in SC_PHASES:
		if not _check(int(phases[phase]["casters_per_pass_min"]) == int(phases[phase]["casters_per_pass_max"]), "shadow casters (" + mode + "): the caster count per pass varied within %s (%s)" % [phase, phases[phase]]):
			return false
	# The world left the caster set: only the node's splats are counted, although the world's records are still drawn.
	if not _check(int(phases["world_off"]["casters_per_pass_max"]) == WI_INSTANCE_SPLATS, "shadow casters (" + mode + "): world off cast %s per pass (expected the node's %d)" % [phases["world_off"]["casters_per_pass_max"], WI_INSTANCE_SPLATS]):
		return false
	# The faded world's rows are still in the caster set: the missing shadows are the multiplier, not the mask.
	if not _check(int(phases["world_faded"]["casters_per_pass_max"]) == int(phases["cast"]["casters_per_pass_min"]), "shadow casters (" + mode + "): world faded cast %s per pass, cast %s (a row left the caster set)" % [phases["world_faded"]["casters_per_pass_max"], phases["cast"]["casters_per_pass_min"]]):
		return false
	# The faded node's row is still in the caster set (it casts and is drawn): its missing shadow is the opacity, not the mask.
	if not _check(int(phases["faded"]["casters_per_pass_max"]) == int(phases["cast"]["casters_per_pass_min"]), "shadow casters (" + mode + "): faded cast %s per pass, cast %s (the faded node's row left the caster set)" % [phases["faded"]["casters_per_pass_max"], phases["cast"]["casters_per_pass_min"]]):
		return false
	# A7b negative control (#1593): with the old refusal forced back, the same quantized world must lose its casters.
	if mode == "quantized" and not await _sc_quantized_refusal_control(renderer, camera, world_node, ball, control_slab, control_ball, deadline, summary):
		return false
	# Per-light accounting (#1313): only add the extra lights after all single-light checks above.
	if not await _run_shadow_caster_per_light_proof(scene, world_node, ball, light, mode):
		return false
	_scene = null
	scene.queue_free()
	await RenderingServer.frame_post_draw
	await RenderingServer.frame_post_draw
	return true


# A7b negative control (#1593; test builds only): GODOTGS_TEST_SHADOW_CASTER_REFUSE_QUANTIZED=1 restores the refusal every
# quantized payload met before the lift. With both blockers casting at full opacity, two consecutive fresh frames must
# then show no cast pass, the old refusal named, and both floor ROIs back at their unshadowed control: the quantized
# proof above can fail. The switch is cleared on every exit.
func _sc_quantized_refusal_control(renderer: GaussianSplatRenderer, camera: Camera3D, world_node: GaussianSplatWorld3D,
		ball: GaussianSplatNode3D, control_slab: float, control_ball: float, deadline: int, summary: Dictionary) -> bool:
	world_node.set_opacity(1.0)
	world_node.set_cast_shadow(true)
	ball.set_opacity(1.0)
	ball.set_cast_shadow(true)
	OS.set_environment("GODOTGS_TEST_SHADOW_CASTER_REFUSE_QUANTIZED", "1")
	var last := {}
	var previous_frame := -1
	var proved := false
	while Time.get_ticks_msec() < deadline:
		await RenderingServer.frame_post_draw
		if Time.get_ticks_msec() >= deadline:
			break
		var what := "shadow casters (quantized) refusal control"
		var sample := _sc_sample(camera, what)
		if sample.is_empty():
			break
		var st := _sc_stats(renderer, what)
		if st.is_empty():
			break
		last = {"frame_count": int(st["frame_count"]), "shadow_caster_frame": int(st["shadow_caster_frame"]),
				"passes_cast": int(st["shadow_caster_passes_cast"]), "passes_refused": int(st["shadow_caster_passes_refused"]),
				"last_refusal": str(st["shadow_caster_last_refusal"]), "slab_ratio": float(sample["slab"]) / control_slab,
				"ball_ratio": float(sample["ball"]) / control_ball}
		var refused: bool = int(last["shadow_caster_frame"]) == int(last["frame_count"]) - 1 and int(last["passes_cast"]) == 0 \
				and int(last["passes_refused"]) > 0 and str(last["last_refusal"]) == SC_QUANTIZED_REFUSAL \
				and float(last["slab_ratio"]) >= SC_GONE_RATIO and float(last["ball_ratio"]) >= SC_GONE_RATIO
		if not refused:
			previous_frame = -1
			continue
		if previous_frame >= 0 and int(last["frame_count"]) == previous_frame + 1:
			proved = true
			break
		previous_frame = int(last["frame_count"])
	OS.unset_environment("GODOTGS_TEST_SHADOW_CASTER_REFUSE_QUANTIZED")
	summary["quantized_refusal_control"] = last
	if not _check(proved, "Negative control: GODOTGS_TEST_SHADOW_CASTER_REFUSE_QUANTIZED=1 left the quantized world casting (or its shadows) within the deadline; last: %s" % str(last)):
		return false
	return _check(Time.get_ticks_msec() < deadline, "Quantized refusal control completed after its deadline")


# Own wall-clock bound, reached by both whole/paged shadow proofs in Resident HLOD Main View.
# A has four cascade passes, B one; require different positive totals without assuming a per-cascade draw list.
# C is an omni light (cube mode). Since #1424 it casts its own positive count on every cube face; a light with no
# submitted passes must still be absent. Moving C forces fresh atlas updates instead of cached omni shadows.
func _run_shadow_caster_per_light_proof(scene: Node3D, world_node: GaussianSplatWorld3D, ball: GaussianSplatNode3D, light_a: DirectionalLight3D, mode: String) -> bool:
	var deadline := Time.get_ticks_msec() + SC_TIMEOUT_MSEC
	world_node.set_opacity(1.0)
	world_node.set_cast_shadow(true)
	ball.set_opacity(1.0)
	ball.set_cast_shadow(true)
	light_a.shadow_enabled = true
	light_a.directional_shadow_mode = DirectionalLight3D.SHADOW_PARALLEL_4_SPLITS
	var light_b := DirectionalLight3D.new()
	light_b.shadow_enabled = true
	light_b.directional_shadow_mode = DirectionalLight3D.SHADOW_ORTHOGONAL
	light_b.directional_shadow_max_distance = light_a.directional_shadow_max_distance
	scene.add_child(light_b)
	light_b.transform = light_a.transform
	var light_c := OmniLight3D.new()
	light_c.shadow_enabled = true
	light_c.omni_range = 20.0
	light_c.position = Vector3(0.0, 6.0, 0.0)
	scene.add_child(light_c)
	var light_ids := {"A": light_a.get_instance().get_id(), "B": light_b.get_instance().get_id(), "C": light_c.get_instance().get_id()}
	var what := "shadow casters per light (%s) (ids=%s per_light=MISSING shadow_light_pass_kinds=MISSING)" % [mode, light_ids]
	for label in light_ids:
		if not _check(int(light_ids[label]) != 0, "%s: light %s has zero scene instance RID (get_instance())" % [what, label]):
			return false
	var renderer := world_node.get_renderer()
	if not _check(renderer != null, "%s: renderer missing" % what):
		return false
	var summary := {}
	var tick := 0
	for with_omni in [true, false]:
		var phase := "ABC" if with_omni else "AB"
		what = "shadow casters per light (%s) %s (ids=%s per_light=MISSING shadow_light_pass_kinds=MISSING)" % [mode, phase, light_ids]
		var before := _sc_stats(renderer, what)
		if before.is_empty():
			return false
		var after_frame := int(before["frame_count"])
		light_c.shadow_enabled = with_omni
		var samples: Array = []
		var last := {}
		var previous_frame := -1
		# Three consecutive fresh samples are a minimum observation count, never an upper polling bound.
		while Time.get_ticks_msec() < deadline and samples.size() < 3:
			tick += 1
			light_c.position.x = 0.02 * sin(tick * 0.3)
			await RenderingServer.frame_post_draw
			if not _check(Time.get_ticks_msec() < deadline, "%s: deadline before fresh per-light accounting completed" % what):
				return false
			var st := _sc_stats(renderer, what)
			if st.is_empty():
				return false
			what = "shadow casters per light (%s) %s (ids=%s per_light=%s shadow_light_pass_kinds=%s)" % [mode, phase, light_ids, st.get("shadow_casters_rastered_per_light", "MISSING"), st.get("shadow_light_pass_kinds", "MISSING")]
			# Check schema before freshness: an old engine must name the missing field, not time out on a sentinel.
			for key in ["shadow_casters_rastered_per_light", "shadow_no_caster_rastered", "shadow_light_frame"]:
				if not _check(st.has(key), "%s: missing renderer field %s" % [what, key]):
					return false
			if not _check(st["shadow_casters_rastered_per_light"] is Dictionary, "%s: shadow_casters_rastered_per_light must be a Dictionary" % what):
				return false
			for key in ["frame_count", "shadow_caster_frame", "shadow_light_frame", "shadow_casters_rastered", "shadow_no_caster_rastered"]:
				if not _check(typeof(st[key]) == TYPE_INT, "%s: %s must be an int" % [what, key]):
					return false
			last = st
			var light_frame := int(st["shadow_light_frame"])
			# Exclude cached pre-transition samples and only compare counters belonging to this rendered frame.
			if light_frame != int(st["frame_count"]) - 1 or light_frame <= after_frame \
					or str(st["hlod_reason"]) != "active" or int(st["hlod_world_draw_records"]) <= 0 or int(st["hlod_instance_draw_records"]) <= 0:
				samples.clear()
				continue
			if light_frame == previous_frame:
				continue
			if previous_frame >= 0 and light_frame != previous_frame + 1:
				samples.clear()
			previous_frame = light_frame
			if not _check(int(st["shadow_caster_frame"]) == light_frame, "%s: scalar shadow_casters_rastered and per-light counts belong to different frames" % what):
				return false
			var per_light: Dictionary = st["shadow_casters_rastered_per_light"]
			for label in (["A", "B", "C"] if with_omni else ["A", "B"]):
				var light_id: int = light_ids[label]
				if not _check(per_light.has(light_id), "%s: missing shadow_casters_rastered_per_light[%s] (light %s)" % [what, light_id, label]):
					return false
				if not _check(typeof(per_light[light_id]) == TYPE_INT, "%s: shadow_casters_rastered_per_light[%s] (light %s) must be an int" % [what, light_id, label]):
					return false
			var a: int = per_light[light_ids["A"]]
			var b: int = per_light[light_ids["B"]]
			var total := int(st["shadow_casters_rastered"])
			if not _check(a > 0 and b > 0 and a != b, "%s: A and B must have different positive caster counts (A=%d B=%d)" % [what, a, b]):
				return false
			if not _check(a != total and b != total, "%s: per-light count copied the scalar shadow_casters_rastered (A=%d B=%d total=%d)" % [what, a, b, total]):
				return false
			var summed := a + b
			if with_omni:
				var c: int = per_light[light_ids["C"]]
				summed += c
				# Before #1424 the omni light C was refused (0 casters, shadow_no_caster_rastered >= 1). #1424 makes the
				# HLOD caster draw omni cube faces, so C must now cast its own positive count on every cube face.
				if not _check(c > 0 and c != a and c != b and int(st["shadow_no_caster_rastered"]) == 0, "%s: omni C must report its own positive caster count and shadow_no_caster_rastered == 0 (#1424) (C=%d A=%d B=%d no_caster=%s)" % [what, c, a, b, st["shadow_no_caster_rastered"]]):
					return false
				var kinds: Dictionary = st.get("shadow_light_pass_kinds", {})
				var c_kind: Dictionary = kinds.get(light_ids["C"], {})
				if not _check(String(c_kind.get("type", "")) == "omni_cube" and int(c_kind.get("passes", 0)) > 0 and int(c_kind.get("cast_passes", -1)) == int(c_kind.get("passes", 0)), "%s: omni C must cast on every cube-face pass (#1424) (kind=%s)" % [what, c_kind]):
					return false
			else:
				if not _check(not per_light.has(light_ids["C"]), "%s: shadow_casters_rastered_per_light[%s] (disabled C) must be absent" % [what, light_ids["C"]]):
					return false
				if not _check(int(st["shadow_no_caster_rastered"]) == 0, "%s: shadow_no_caster_rastered must reset to 0 with only A and B (got %s)" % [what, st["shadow_no_caster_rastered"]]):
					return false
			if not _check(summed == total, "%s: per-light sum %d != same-frame shadow_casters_rastered %d" % [what, summed, total]):
				return false
			samples.append({"frame_count": st["frame_count"], "shadow_light_frame": light_frame,
					"shadow_casters_rastered_per_light": per_light.duplicate(), "shadow_casters_rastered": total,
					"shadow_no_caster_rastered": st["shadow_no_caster_rastered"]})
		if not _check(Time.get_ticks_msec() < deadline and samples.size() == 3, "%s: deadline; never obtained three fresh active frames with shadow_light_frame == frame_count - 1 after %d (last light frame=%s frame_count=%s reason=%s)" % [what, after_frame, last.get("shadow_light_frame", "MISSING"), last.get("frame_count", "MISSING"), last.get("hlod_reason", "MISSING")]):
			return false
		summary[phase] = samples
	_metrics["shadow_casters_per_light_" + mode] = summary
	return _check(Time.get_ticks_msec() < deadline, "%s: proof completed after its deadline" % what)


# An idle streamed world keeps its objects casting (Codex P2/P1 on #1316). While a paged world's cut loads, the route draws
# the admitted objects alone (ADR 4.4, idle_hlod_streaming_bundle with instances); their shadow must not vanish. The
# startup loading frames are judged when they occur (timing-dependent, reported, not required). The required evidence is a
# held phase: the TESTS_ENABLED hook test_set_hlod_hold_world_idle keeps the active paged world idle (reason
# hlod_test_world_held_idle), and at least SC_IDLE_FRAMES consecutive frames after an objects-only frame must each cast
# exactly the node's splats; fewer by the deadline is a failure, never a pass (absence of a signal is not a pass).
const SC_IDLE_FRAMES := 5
const SC_IDLE_REASON := "hlod_test_world_held_idle"


func _sc_judge_idle(st: Dictionary, what: String) -> bool:
	if not _check(int(st["shadow_caster_frame"]) == int(st["frame_count"]) - 1 and int(st["shadow_caster_passes_cast"]) > 0, "%s: the objects the idle world still draws cast nothing (passes cast %s, refused %s, last refusal %s)" % [what, st["shadow_caster_passes_cast"], st["shadow_caster_passes_refused"], st["shadow_caster_last_refusal"]]):
		return false
	var per_pass := _sc_casters_per_casting_pass(st, what)
	if per_pass < 0:
		return false
	return _check(per_pass == WI_INSTANCE_SPLATS, "%s: cast %d per pass (expected the node's %d, no world records)" % [what, per_pass, WI_INSTANCE_SPLATS])


func _sc_release_hold(renderer: GaussianSplatRenderer) -> bool:
	renderer.test_set_hlod_hold_world_idle(false)
	return false


func _run_shadow_caster_idle_world_proof() -> bool:
	var deadline := Time.get_ticks_msec() + SC_TIMEOUT_MSEC
	var world := _sc_slab(true)
	if not _check(world != null, "shadow casters (idle): paged slab bake/load failed"):
		return false
	var scene := Node3D.new()
	get_root().add_child(scene)
	_scene = scene
	var camera := Camera3D.new()
	scene.add_child(camera)
	camera.look_at_from_position(Vector3(0.0, 10.0, 10.0), Vector3.ZERO, Vector3.UP)
	camera.make_current()
	var light := DirectionalLight3D.new()
	light.shadow_enabled = true
	light.directional_shadow_max_distance = 40.0
	scene.add_child(light)
	light.look_at_from_position(Vector3(0.0, 10.0, 0.0), Vector3(0.0, 10.0, 0.0) + SC_LIGHT_DIR.normalized(), Vector3.FORWARD)
	var world_node := GaussianSplatWorld3D.new()
	world_node.set_auto_apply_on_ready(false)
	world_node.world = world
	world_node.set_hlod_tau_px(0.5)
	world_node.set_cast_shadow(true)
	scene.add_child(world_node)
	world_node.apply_world()
	var ball := GaussianSplatNode3D.new()
	ball.set_splat_asset(_wi_ball(Color(0.2, 0.8, 0.2), 7))
	ball.set_cast_shadow(true)
	ball.position = SC_BALL_CENTER
	scene.add_child(ball)
	var judged := 0
	var loading_seen := 0
	var active := 0
	var previous := {}
	while Time.get_ticks_msec() < deadline and active < 10:
		await RenderingServer.frame_post_draw
		if not _check(Time.get_ticks_msec() < deadline, "shadow casters (idle): deadline"):
			return false
		var renderer := world_node.get_renderer()
		if renderer == null:
			previous = {}
			continue
		var st := renderer.get_render_stats()
		for key in SC_STAT_KEYS:
			if not _check(st.has(key), "shadow casters (idle): missing renderer field %s" % key):
				return false
		var idle_with_objects := str(st["hlod_reason"]) == "hlod_stream_loading" and int(st["hlod_world_draw_records"]) == 0 and int(st["hlod_instance_draw_records"]) > 0
		loading_seen += 1 if idle_with_objects else 0
		active = active + 1 if str(st["hlod_reason"]) == "active" else 0
		# This frame's shadow passes drew the list the previous frame's main view uploaded.
		if not previous.is_empty() and int(st["frame_count"]) == int(previous["frame_count"]) + 1 and bool(previous["idle_with_objects"]):
			if not _sc_judge_idle(st, "shadow casters (idle startup) frame_count %s after an objects-only frame" % st["frame_count"]):
				return false
			judged += 1
		previous = {"frame_count": int(st["frame_count"]), "idle_with_objects": idle_with_objects}
	if not _check(active >= 10, "shadow casters (idle): the paged world never became active"):
		return false
	# Held phase (required): the active paged world held idle by the test hook.
	var held_renderer := world_node.get_renderer()
	if not _check(held_renderer != null and held_renderer.has_method("test_set_hlod_hold_world_idle"), "shadow casters (idle held): test_set_hlod_hold_world_idle is unavailable (TESTS_ENABLED build required)"):
		return false
	held_renderer.test_set_hlod_hold_world_idle(true)
	var held_judged := 0
	var held_previous := {}
	while Time.get_ticks_msec() < deadline and held_judged < SC_IDLE_FRAMES:
		await RenderingServer.frame_post_draw
		if not _check(Time.get_ticks_msec() < deadline, "shadow casters (idle held): deadline (judged %d of %d)" % [held_judged, SC_IDLE_FRAMES]):
			return _sc_release_hold(held_renderer)
		var st := held_renderer.get_render_stats()
		for key in SC_STAT_KEYS:
			if not _check(st.has(key), "shadow casters (idle held): missing renderer field %s" % key):
				return _sc_release_hold(held_renderer)
		var held := str(st["hlod_reason"]) == SC_IDLE_REASON
		if held and not _check(int(st["hlod_world_draw_records"]) == 0 and int(st["hlod_instance_draw_records"]) > 0, "shadow casters (idle held): the held world drew %s world / %s object records (expected 0 / > 0)" % [st["hlod_world_draw_records"], st["hlod_instance_draw_records"]]):
			return _sc_release_hold(held_renderer)
		if not held_previous.is_empty() and bool(held_previous["held"]):
			# Every frame after a held frame is judged; losing the hold or skipping a frame fails the run.
			if not _check(held and int(st["frame_count"]) == int(held_previous["frame_count"]) + 1, "shadow casters (idle held): the hold was lost or a frame was skipped (reason %s, frame_count %s after %s)" % [st["hlod_reason"], st["frame_count"], held_previous["frame_count"]]):
				return _sc_release_hold(held_renderer)
			if not _sc_judge_idle(st, "shadow casters (idle held) frame_count %s" % st["frame_count"]):
				return _sc_release_hold(held_renderer)
			held_judged += 1
		held_previous = {"frame_count": int(st["frame_count"]), "held": held}
	held_renderer.test_set_hlod_hold_world_idle(false)
	if not _check(held_judged >= SC_IDLE_FRAMES, "shadow casters (idle held): only %d of %d held idle frames judged" % [held_judged, SC_IDLE_FRAMES]):
		return false
	# Released: the world becomes active again.
	var reactive := 0
	while Time.get_ticks_msec() < deadline and reactive < 3:
		await RenderingServer.frame_post_draw
		reactive = reactive + 1 if str(held_renderer.get_render_stats().get("hlod_reason", "")) == "active" else 0
	if not _check(reactive >= 3, "shadow casters (idle held): the world did not become active after the hold was released"):
		return false
	_metrics["shadow_casters_idle_world"] = {"loading_frames_with_objects": loading_seen, "idle_frames_judged": judged, "held_idle_frames_judged": held_judged}
	_scene = null
	scene.queue_free()
	await RenderingServer.frame_post_draw
	await RenderingServer.frame_post_draw
	return true


# ---------------------------------------------------------------------------------------------------------------------
# Shadow receivers (#1095 slice 1 review). Casters: a node ball above a wavy splat slab (the splat receiver), three node
# balls spread in depth over the mesh floor and a 12 m node rod whose floor shadow crosses cascade splits (the mesh
# receiver, at least two cascades). Every changed pixel between a no-caster control and the cast frame is attributed:
#   - each shadow blob (connected component of the thresholded control - cast difference) must lie, pixel for pixel,
#     inside the light-swept footprint of exactly one caster (traced back along the light to the caster's height);
#     the slab's own floor shadow is allowed but not counted; anything else (duplicates, misplaced copies,
#     self-shadow blotches on the slab) fails;
#   - every counted caster has exactly one blob (blob count == caster count);
#   - the rod's blob is one component across the cascade splits and its per-row width changes smoothly;
#   - a shadowed splat keeps its ambient term (not pure black).
const SR_SIZE := Vector2i(512, 512)
const SR_FRAMES := 12
const SR_DIFF := 0.08 # Luminance drop that counts as shadow.
const SR_MIN_BLOB := 12 # Pixels; smaller components are noise and still fail if unattributable (see below).
const SR_MARGIN := 0.25 # Metres around a caster footprint (soft edge, PCF, splat falloff).
const SR_SLAB_CENTER := Vector3(-3.5, 1.5, -2.0)
const SR_SLAB_HALF := 2.0
const SR_SLAB_N := 160
const SR_BALL_R := 0.45 # _wi_ball: radius 0.35 + splat sigma.


func _sr_slab() -> GaussianSplatWorld:
	var data := GaussianData.new()
	data.resize(SR_SLAB_N * SR_SLAB_N)
	var pos := PackedVector3Array()
	var sc := PackedVector3Array()
	var rot: Array[Quaternion] = []
	var op := PackedFloat32Array()
	var sh := PackedFloat32Array()
	var tan_col := _wi_dc(Color(0.8, 0.72, 0.6))
	var step := 2.0 * SR_SLAB_HALF / SR_SLAB_N
	for iz in range(SR_SLAB_N):
		for ix in range(SR_SLAB_N):
			var x := -SR_SLAB_HALF + step * (ix + 0.5)
			var z := -SR_SLAB_HALF + step * (iz + 0.5)
			# A wavy sheet (slopes up to ~0.3): the receiver case that exposed billboard self-shadowing.
			pos.append(SR_SLAB_CENTER + Vector3(x, 0.1 * sin(x * 3.2) * cos(z * 3.2), z))
			sc.append(Vector3(step * 0.96, 0.01, step * 0.96))
			rot.append(Quaternion())
			op.append(0.9)
			sh.append_array(tan_col)
	data.set_positions(pos)
	data.set_scales(sc)
	data.set_rotations(rot)
	data.set_opacities(op)
	data.set_spherical_harmonics(sh)
	var w := GaussianSplatWorld.new()
	w.gaussian_data = data
	if w.bake_hlod() != OK or not w.has_hlod_tree():
		return null
	return w


func _sr_rod(length: float) -> GaussianSplatAsset:
	var count := 1200
	var a := GaussianSplatAsset.new()
	a.set_splat_count(count)
	var p := PackedFloat32Array()
	var s := PackedFloat32Array()
	var r := PackedFloat32Array()
	var dc := PackedFloat32Array()
	var o := PackedFloat32Array()
	var d := _wi_dc(Color(0.9, 0.3, 0.9))
	for i in range(count):
		var t := -0.5 * length + length * (i + 0.5) / count
		p.append_array(PackedFloat32Array([0.0, 0.0, t]))
		s.append_array(PackedFloat32Array([0.12, 0.12, 0.12]))
		r.append_array(PackedFloat32Array([0.0, 0.0, 0.0, 1.0]))
		dc.append_array(d)
		o.append(6.0)
	a.set_positions(p)
	a.set_scales(s)
	a.set_rotations(r)
	a.set_sh_dc_coefficients(dc)
	a.set_opacity_logits(o)
	return a


# A caster: a horizontal segment [a, b] at height a.y with footprint radius r (a ball is a = b).
func _sr_caster(name: String, a: Vector3, b: Vector3, r: float, counted: bool, rect: bool = false) -> Dictionary:
	return {"name": name, "a": a, "b": b, "r": r, "counted": counted, "rect": rect}


func _sr_seg_dist(p: Vector3, a: Vector3, b: Vector3) -> float:
	var ab := b - a
	var t := 0.0 if ab.length_squared() < 1e-9 else clampf((p - a).dot(ab) / ab.length_squared(), 0.0, 1.0)
	return p.distance_to(a + ab * t)


# Which receiver a pixel sees: the slab (plane y = slab height inside its rect) or the floor (y = 0). Pixels near the
# slab edge are "edge" (excluded), as are pixels whose camera ray passes a caster.
func _sr_receiver(camera: Camera3D, px: Vector2, casters: Array) -> Dictionary:
	var o := camera.project_ray_origin(px)
	var n := camera.project_ray_normal(px)
	for c in casters:
		if c["rect"]:
			continue
		# Ray-to-caster distance by sampling the ray around the caster's depth: closest approach to the segment.
		var mid: Vector3 = (c["a"] + c["b"]) * 0.5
		var t0 := (mid - o).dot(n)
		var best := INF
		for k in range(-12, 13):
			var tt := t0 + k * 0.5
			if tt > 0.0:
				best = min(best, _sr_seg_dist(o + n * tt, c["a"], c["b"]))
		if best < float(c["r"]) + 0.2:
			return {"kind": "caster"}
	if absf(n.y) < 1e-6:
		return {"kind": "none"}
	var ts := (SR_SLAB_CENTER.y - o.y) / n.y
	if ts > 0.0:
		var ps := o + n * ts
		var dx := absf(ps.x - SR_SLAB_CENTER.x)
		var dz := absf(ps.z - SR_SLAB_CENTER.z)
		if dx <= SR_SLAB_HALF + 0.2 and dz <= SR_SLAB_HALF + 0.2:
			if dx >= SR_SLAB_HALF - 0.25 or dz >= SR_SLAB_HALF - 0.25:
				return {"kind": "edge"}
			return {"kind": "slab", "p": ps}
	var tf := -o.y / n.y
	if tf <= 0.0:
		return {"kind": "none"}
	return {"kind": "floor", "p": o + n * tf}


# Index of the caster whose light-swept footprint contains receiver point p, or -1.
func _sr_owner(p: Vector3, casters: Array) -> int:
	var d := SC_LIGHT_DIR.normalized()
	for i in range(casters.size()):
		var c: Dictionary = casters[i]
		var ca: Vector3 = c["a"]
		var h: float = ca.y
		if h <= p.y + 0.05:
			continue
		var q := p - d * ((p.y - h) / d.y) # Back along the light, up to the caster's height.
		if c["rect"]:
			if absf(q.x - SR_SLAB_CENTER.x) <= SR_SLAB_HALF + SR_MARGIN and absf(q.z - SR_SLAB_CENTER.z) <= SR_SLAB_HALF + SR_MARGIN:
				return i
		elif _sr_seg_dist(q, c["a"], c["b"]) <= float(c["r"]) + SR_MARGIN:
			return i
	return -1


func _sr_components(mask: PackedByteArray, w: int, h: int) -> Array:
	var label := PackedInt32Array()
	label.resize(w * h)
	label.fill(-1)
	var comps: Array = []
	for start in range(w * h):
		if mask[start] == 0 or label[start] >= 0:
			continue
		var pixels := PackedInt32Array()
		var stack := PackedInt32Array([start])
		label[start] = comps.size()
		while not stack.is_empty():
			var i: int = stack[stack.size() - 1]
			stack.resize(stack.size() - 1)
			pixels.append(i)
			var x := i % w
			var y := i / w
			for nb in [[x - 1, y], [x + 1, y], [x, y - 1], [x, y + 1]]:
				if nb[0] < 0 or nb[1] < 0 or nb[0] >= w or nb[1] >= h:
					continue
				var j: int = nb[1] * w + nb[0]
				if mask[j] != 0 and label[j] < 0:
					label[j] = comps.size()
					stack.append(j)
		comps.append(pixels)
	return comps


func _sr_analyse(camera: Camera3D, control: Image, cast: Image, casters: Array, what: String, summary: Dictionary) -> bool:
	var w := cast.get_width()
	var h := cast.get_height()
	var mask := PackedByteArray()
	mask.resize(w * h)
	var recv := []
	recv.resize(w * h)
	var slab_shadow_lum := []
	# Classify only the pixels that got darker (the analysis cost is per shadow pixel, not per pixel).
	for y in range(h):
		for x in range(w):
			var drop := control.get_pixel(x, y).get_luminance() - cast.get_pixel(x, y).get_luminance()
			if drop < SR_DIFF:
				continue
			var i := y * w + x
			var r := _sr_receiver(camera, Vector2(x + 0.5, y + 0.5), casters)
			if r["kind"] != "slab" and r["kind"] != "floor":
				continue
			recv[i] = r
			mask[i] = 1
			if r["kind"] == "slab":
				slab_shadow_lum.append(cast.get_pixel(x, y).get_luminance())
	var comps := _sr_components(mask, w, h)
	var per_caster := []
	per_caster.resize(casters.size())
	per_caster.fill(0)
	var blobs := []
	for comp in comps:
		var owners := {}
		var unowned := 0
		var receivers := {}
		var first: int = comp[0]
		var sample_px := Vector2i(first % w, first / w)
		for i in comp:
			var r: Dictionary = recv[i]
			receivers[r["kind"]] = true
			var o := _sr_owner(r["p"], casters)
			if o < 0:
				unowned += 1
			else:
				owners[o] = int(owners.get(o, 0)) + 1
		var blob := {"pixels": comp.size(), "unowned": unowned, "owners": owners.keys().map(func(k): return casters[k]["name"]),
				"receivers": receivers.keys(), "at": sample_px}
		blobs.append(blob)
		# No shadow where no caster is above: every shadow pixel lies in some caster's footprint.
		if not _check(unowned == 0, "%s: shadow blob of %d px at %s on %s has %d px under no caster (duplicate, misplaced copy or self-shadow)" % [what, comp.size(), sample_px, receivers.keys(), unowned]):
			summary["blobs"] = blobs
			return false
		if not _check(owners.size() == 1, "%s: one shadow blob at %s spans casters %s" % [what, sample_px, blob["owners"]]):
			summary["blobs"] = blobs
			return false
		if comp.size() >= SR_MIN_BLOB:
			per_caster[owners.keys()[0]] += 1
	summary["blobs"] = blobs
	for i in range(casters.size()):
		var c: Dictionary = casters[i]
		if c["counted"] and not _check(per_caster[i] == 1, "%s: caster %s has %d shadow blobs (expected exactly 1)" % [what, c["name"], per_caster[i]]):
			return false
	# A shadowed splat keeps ambient: never pure black.
	if not _check(slab_shadow_lum.size() >= SR_MIN_BLOB, "%s: no shadow measured on the splat receiver" % what):
		return false
	var darkest: float = slab_shadow_lum.min()
	summary["slab_shadow_min_luminance"] = darkest
	if not _check(darkest > 0.02, "%s: a shadowed splat is pure black (luminance %.3f): the ambient term was removed" % [what, darkest]):
		return false
	# Cascade seams: the rod's shadow is one component (checked above) and its width per image row changes smoothly.
	var rod_index := -1
	for i in range(casters.size()):
		if casters[i]["name"] == "rod":
			rod_index = i
	var widths := {}
	for comp in comps:
		if comp.size() < SR_MIN_BLOB or _sr_owner(recv[comp[0]]["p"], casters) != rod_index:
			continue
		for i in comp:
			var y: int = int(i) / w
			widths[y] = int(widths.get(y, 0)) + 1
	var rows := widths.keys()
	rows.sort()
	if not _check(rows.size() >= 20, "%s: the rod's shadow covers only %d rows" % [what, rows.size()]):
		return false
	var worst := 0
	# The rod's two ends taper (round splat caps): the seam check runs on the profile without 3 rows at each end.
	for k in range(4, rows.size() - 3):
		if int(rows[k]) != int(rows[k - 1]) + 1:
			_check(false, "%s: the rod's shadow is broken between rows %d and %d (cascade seam)" % [what, rows[k - 1], rows[k]])
			return false
		var a: int = int(widths[rows[k - 1]])
		var b: int = int(widths[rows[k]])
		worst = max(worst, absi(a - b))
		if not _check(absi(a - b) <= max(3, int(0.35 * max(a, b))), "%s: the rod's shadow width jumps %d -> %d px at row %d (cascade seam discontinuity)" % [what, a, b, rows[k]]):
			return false
	summary["rod_rows"] = rows.size()
	summary["rod_max_row_width_step"] = worst
	return true


func _run_shadow_receiver_proof() -> bool:
	var deadline := Time.get_ticks_msec() + SC_TIMEOUT_MSEC
	get_root().size = SR_SIZE
	var world := _sr_slab()
	if not _check(world != null, "shadow receivers: slab world bake failed"):
		return false
	var scene := Node3D.new()
	get_root().add_child(scene)
	_scene = scene
	var env := Environment.new()
	env.background_mode = Environment.BG_COLOR
	env.background_color = Color.BLACK
	env.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	env.ambient_light_color = Color.WHITE
	env.ambient_light_energy = 0.15
	var world_env := WorldEnvironment.new()
	world_env.environment = env
	scene.add_child(world_env)
	var camera := Camera3D.new()
	camera.fov = 70.0
	camera.near = 0.1
	camera.far = 100.0
	scene.add_child(camera)
	camera.look_at_from_position(Vector3(0.0, 8.0, 9.0), Vector3(0.5, 0.0, -4.0), Vector3.UP)
	camera.make_current()
	var light := DirectionalLight3D.new()
	light.shadow_enabled = true
	light.light_energy = 0.5
	light.directional_shadow_mode = DirectionalLight3D.SHADOW_PARALLEL_4_SPLITS
	light.directional_shadow_max_distance = 40.0
	light.directional_shadow_split_1 = 0.25
	light.directional_shadow_split_2 = 0.4
	light.directional_shadow_split_3 = 0.6
	scene.add_child(light)
	light.look_at_from_position(Vector3(0.0, 10.0, 0.0), Vector3(0.0, 10.0, 0.0) + SC_LIGHT_DIR.normalized(), Vector3.FORWARD)
	var floor_mesh := PlaneMesh.new()
	floor_mesh.size = Vector2(80.0, 80.0)
	var floor_material := StandardMaterial3D.new()
	floor_material.albedo_color = Color.WHITE
	floor_material.roughness = 1.0
	floor_mesh.material = floor_material
	var floor_node := MeshInstance3D.new()
	floor_node.mesh = floor_mesh
	floor_node.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	scene.add_child(floor_node)
	var world_node := GaussianSplatWorld3D.new()
	world_node.set_auto_apply_on_ready(false)
	world_node.world = world
	world_node.set_hlod_tau_px(0.5)
	world_node.set_cast_shadow(false)
	scene.add_child(world_node)
	world_node.apply_world()
	# Casters (node instances) and their footprints. The slab's own floor shadow is allowed, not counted.
	var casters := [_sr_caster("slab", SR_SLAB_CENTER, SR_SLAB_CENTER, 0.0, false, true)]
	var nodes: Array = []
	var ball_spots := [["ball_on_slab", SR_SLAB_CENTER + Vector3(-0.4, 1.1, 0.0)], ["ball_near", Vector3(1.5, 1.2, 2.5)],
			["ball_mid", Vector3(2.5, 1.2, -6.0)], ["ball_far", Vector3(3.5, 1.2, -14.0)]]
	for spot in ball_spots:
		var b := GaussianSplatNode3D.new()
		b.set_splat_asset(_wi_ball(Color(0.2, 0.8, 0.2), 31 + nodes.size()))
		b.set_cast_shadow(false)
		b.position = spot[1]
		scene.add_child(b)
		nodes.append(b)
		casters.append(_sr_caster(spot[0], spot[1], spot[1], SR_BALL_R, true))
	var rod := GaussianSplatNode3D.new()
	# On the left, so the camera sees its floor shadow (the light travels +x): from ~15 m to ~25 m away, across the
	# 16 m and 24 m cascade splits.
	rod.set_splat_asset(_sr_rod(12.0))
	rod.set_cast_shadow(false)
	var rod_center := Vector3(-8.5, 1.5, -7.0)
	rod.position = rod_center
	scene.add_child(rod)
	nodes.append(rod)
	casters.append(_sr_caster("rod", rod_center + Vector3(0, 0, -6.0), rod_center + Vector3(0, 0, 6.0), 0.3, true))
	# Warm-up: route active with both producers.
	var renderer: GaussianSplatRenderer = null
	var stable := 0
	var last := {}
	while Time.get_ticks_msec() < deadline and stable < 10:
		await RenderingServer.frame_post_draw
		renderer = world_node.get_renderer()
		if renderer == null:
			continue
		last = renderer.get_render_stats()
		if str(last.get("hlod_reason", "")) == "active" and int(last.get("hlod_world_draw_records", 0)) > 0 and int(last.get("hlod_instance_draw_records", 0)) > 0:
			stable += 1
		else:
			stable = 0
	if not _check(stable >= 10, "shadow receivers: world + instances never became active together (reason=%s)" % last.get("hlod_reason", "MISSING")):
		return false
	var summary := {}
	for f in range(SR_FRAMES):
		await RenderingServer.frame_post_draw
	var control := get_root().get_texture().get_image()
	if not _check(control != null and control.get_size() == SR_SIZE and _sc_save(control, "receivers_control", summary), "shadow receivers: control capture missing"):
		return false
	world_node.set_cast_shadow(true)
	for n in nodes:
		n.set_cast_shadow(true)
	var settle := 0
	while Time.get_ticks_msec() < deadline and settle < 20:
		await RenderingServer.frame_post_draw
		settle += 1
	var checked := 0
	for f in range(3):
		await RenderingServer.frame_post_draw
		var what := "shadow receivers frame %d" % f
		if not _check(Time.get_ticks_msec() < deadline, "%s: deadline" % what):
			return false
		var st := _sc_stats(renderer, what)
		if st.is_empty() or not _sc_route_active(st, what):
			return false
		if not _check(int(st["shadow_caster_frame"]) == int(st["frame_count"]) - 1 and int(st["shadow_casters_rastered"]) > 0 and int(st["shadow_caster_passes_cast"]) >= 2, "%s: caster pass missing (frame %s/%s, rastered %s, passes %s)" % [what, st["shadow_caster_frame"], st["frame_count"], st["shadow_casters_rastered"], st["shadow_caster_passes_cast"]]):
			return false
		var cast := get_root().get_texture().get_image()
		if f == 0 and not _sc_save(cast, "receivers_cast", summary):
			return false
		if not _sr_analyse(camera, control, cast, casters, what, summary):
			_metrics["shadow_receivers"] = summary
			return false
		checked += 1
	_metrics["shadow_receivers"] = summary
	if not _check(checked == 3, "shadow receivers: %d of 3 frames analysed" % checked):
		return false
	_scene = null
	scene.queue_free()
	await RenderingServer.frame_post_draw
	await RenderingServer.frame_post_draw
	get_root().size = WI_SIZE
	return true


# ADR one-route section 12.7, PR-1: the objects-only HLOD bundle (P0 absent). A scene with GaussianSplatNode3D objects and
# no world cut takes the HLOD route with an empty row 0, and its objects cast through the HLOD splat caster: there is no
# canonical caster. This phase runs FIRST, in its own scene with no world, and must fail on a base without PR-1.
#   G1-1 node_only - one node ball under a DirectionalLight3D (one orthogonal pass): on every judged frame hlod_reason is
#                   "active" with hlod_objects_only, no world record, the node's records drawn; the frame's shadow pass is
#                   fresh (shadow_caster_frame == frame_count - 1), its route label SHADOW_HLOD_SPLAT_CASTERS, the splats it
#                   rastered == the asset's splats (also shadow_casters_rastered), and its depth size == its atlas rect.
#   G1-2 moved_1565 - the #1565 predicate unchanged (not NO_CASTER_RASTERED, rastered == the 9 splats inside the light's
#                   view, depth == atlas rect), on a director-backed node scene instead of a bare renderer: a 9-splat
#                   3 x 3 card replaces the ball.
#   no_cast       - forcing control (b): the node's cast_shadow off. No frame may satisfy the G1-1 shadow predicate.
#   world_drop    - a world WITHOUT an HLOD tree beside the node: the objects stay active; the dropped world is named
#                   (hlod_world_producer_reason = hlod_world_without_snapshot:<cause>) and counted.
#   orthographic  - an orthographic view takes the relative route (PR-9) and draws the objects (path (c) is gone, PR-11a-1).
# A missing stat key fails. Forcing control (a) (GODOTGS_TEST_HLOD_SHADOW_OWNER_REQUIRES_SNAPSHOT=1, tests builds) restores
# the pre-PR-1 snapshot gate of the shadow route owner: G1-1 must then fail on its shadow route label.
const NO_TIMEOUT_MSEC := 90_000
const NO_FRAMES := 20
const NO_BALL_CENTER := Vector3(0.0, 1.5, -2.0)
const NO_STAT_KEYS := ["frame_count", "hlod_reason", "hlod_objects_only", "hlod_world_draw_records", "hlod_instance_draw_records",
		"hlod_world_producer_reason", "hlod_world_producer_dropped_frames", "shadow_caster_frame", "shadow_casters_rastered",
		"shadow_caster_last_refusal", "shadow_last_pass_valid", "shadow_last_route_label", "shadow_last_rastered_splats",
		"shadow_last_depth_size", "shadow_last_atlas_size", "shadow_last_renderer_frame"]


# Awaits one frame and fails the scenario when that frame ended past the phase's wall-clock bound: a frame that finished
# after the deadline never counts toward a pass, nor toward the consecutive frames of a judged phase (tests/AGENTS.md).
func _no_frame(deadline: int, what: String) -> bool:
	await RenderingServer.frame_post_draw
	var now := Time.get_ticks_msec()
	return _check(now <= deadline, "%s: the phase's wall-clock deadline passed (%d ms over) before the judged frames completed" % [what, now - deadline])


func _no_stats(renderer: GaussianSplatRenderer, what: String) -> Dictionary:
	var stats := renderer.get_render_stats()
	for key in NO_STAT_KEYS:
		if not _check(stats.has(key), "%s: missing renderer field %s" % [what, key]):
			return {}
	return stats


func _no_card9() -> GaussianSplatAsset:
	# The #1565 cluster: 9 opaque splats in a 3 x 3 grid, 0.5 m apart, facing the light.
	var a := GaussianSplatAsset.new()
	a.set_splat_count(9)
	var p := PackedFloat32Array()
	var s := PackedFloat32Array()
	var r := PackedFloat32Array()
	var dc := PackedFloat32Array()
	var o := PackedFloat32Array()
	var d := _wi_dc(Color(0.9, 0.9, 0.2))
	for iy in range(3):
		for ix in range(3):
			p.append_array(PackedFloat32Array([-0.5 + 0.5 * ix, 0.0, -0.5 + 0.5 * iy]))
			s.append_array(PackedFloat32Array([0.15, 0.03, 0.15]))
			r.append_array(PackedFloat32Array([0.0, 0.0, 0.0, 1.0]))
			dc.append_array(d)
			o.append(6.0)
	a.set_positions(p)
	a.set_scales(s)
	a.set_rotations(r)
	a.set_sh_dc_coefficients(dc)
	a.set_opacity_logits(o)
	return a


# The G1-1 / G1-2 shadow predicate on one frame's stats: the empty string when it holds, otherwise why not.
func _no_shadow_predicate(st: Dictionary, splats: int) -> String:
	if not bool(st["shadow_last_pass_valid"]):
		return "no shadow hook exit recorded"
	# The route label first: it is written by every route's hook exit, so a canonical pass names itself here.
	if str(st["shadow_last_route_label"]) != "SHADOW_HLOD_SPLAT_CASTERS":
		return "shadow route %s (last caster refusal %s)" % [st["shadow_last_route_label"], st["shadow_caster_last_refusal"]]
	if int(st["shadow_caster_frame"]) != int(st["frame_count"]) - 1:
		return "no fresh shadow pass (shadow_caster_frame %s, frame_count %s)" % [st["shadow_caster_frame"], st["frame_count"]]
	if int(st["shadow_last_rastered_splats"]) != splats or int(st["shadow_casters_rastered"]) != splats:
		return "rastered %s (frame total %s), asset splats %d" % [st["shadow_last_rastered_splats"], st["shadow_casters_rastered"], splats]
	if Vector2i(st["shadow_last_depth_size"]) != Vector2i(st["shadow_last_atlas_size"]) or Vector2i(st["shadow_last_atlas_size"]) == Vector2i():
		return "depth %s, atlas rect %s" % [st["shadow_last_depth_size"], st["shadow_last_atlas_size"]]
	return ""


func _no_route_predicate(st: Dictionary) -> String:
	if str(st["hlod_reason"]) != "active":
		return "hlod_reason %s" % st["hlod_reason"]
	if not bool(st["hlod_objects_only"]):
		return "not an objects-only bundle"
	if int(st["hlod_world_draw_records"]) != 0 or int(st["hlod_instance_draw_records"]) <= 0:
		return "world records %s, instance records %s" % [st["hlod_world_draw_records"], st["hlod_instance_draw_records"]]
	return ""


# Waits (wall clock) for the first frame where both predicates hold, then requires NO_FRAMES consecutive frames where they
# hold. Returns the per-phase summary, or {} after failing the scenario.
func _no_judge(renderer: GaussianSplatRenderer, splats: int, what: String, deadline: int) -> Dictionary:
	var why := "no frame"
	var last := {}
	while Time.get_ticks_msec() < deadline:
		if not await _no_frame(deadline, what):
			return {}
		last = _no_stats(renderer, what)
		if last.is_empty():
			return {}
		why = _no_route_predicate(last)
		if why.is_empty():
			why = _no_shadow_predicate(last, splats)
		if why.is_empty():
			break
	if not why.is_empty():
		_metrics["node_only_last_stats"] = {"hlod_reason": str(last.get("hlod_reason", "MISSING")),
				"hlod_objects_only": last.get("hlod_objects_only", "MISSING"),
				"shadow_last_route_label": str(last.get("shadow_last_route_label", "MISSING")),
				"shadow_casters_rastered": last.get("shadow_casters_rastered", "MISSING")}
	if not _check(why.is_empty(), "%s: the objects-only route never cast (%s)" % [what, why]):
		return {}
	var first_frame := int(last["frame_count"])
	for i in range(NO_FRAMES):
		if not await _no_frame(deadline, what):
			return {}
		var st := _no_stats(renderer, what)
		if st.is_empty():
			return {}
		var route_why := _no_route_predicate(st)
		if not _check(route_why.is_empty(), "%s: frame %d: %s" % [what, i, route_why]):
			return {}
		var shadow_why := _no_shadow_predicate(st, splats)
		if not _check(shadow_why.is_empty(), "%s: frame %d: %s" % [what, i, shadow_why]):
			return {}
		last = st
	return {"first_frame": first_frame, "last_frame": int(last["frame_count"]), "frames": NO_FRAMES,
			"route_label": str(last["shadow_last_route_label"]), "rastered": int(last["shadow_last_rastered_splats"]),
			"depth_size": str(last["shadow_last_depth_size"]), "atlas_size": str(last["shadow_last_atlas_size"]),
			"instance_draw_records": int(last["hlod_instance_draw_records"])}


func _no_scene(asset: GaussianSplatAsset) -> Dictionary:
	var scene := Node3D.new()
	get_root().add_child(scene)
	_scene = scene
	var env := Environment.new()
	env.background_mode = Environment.BG_COLOR
	env.background_color = Color.BLACK
	var world_env := WorldEnvironment.new()
	world_env.environment = env
	scene.add_child(world_env)
	var camera := Camera3D.new()
	camera.fov = 60.0
	camera.near = 0.1
	camera.far = 50.0
	scene.add_child(camera)
	camera.look_at_from_position(Vector3(0.0, 3.0, 3.0), NO_BALL_CENTER, Vector3.UP)
	camera.make_current()
	var light := DirectionalLight3D.new()
	light.shadow_enabled = true
	light.directional_shadow_mode = DirectionalLight3D.SHADOW_ORTHOGONAL # One pass per frame: one atlas rect.
	light.directional_shadow_max_distance = 20.0
	scene.add_child(light)
	light.look_at_from_position(Vector3(0.0, 6.0, 0.0), Vector3(0.0, 6.0, 0.0) + SC_LIGHT_DIR.normalized(), Vector3.FORWARD)
	var floor_mesh := PlaneMesh.new()
	floor_mesh.size = Vector2(12.0, 12.0)
	var floor_node := MeshInstance3D.new()
	floor_node.mesh = floor_mesh
	floor_node.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	scene.add_child(floor_node)
	var node := GaussianSplatNode3D.new()
	node.set_splat_asset(asset)
	node.set_cast_shadow(true)
	node.position = NO_BALL_CENTER
	scene.add_child(node)
	return {"scene": scene, "node": node, "camera": camera}


func _no_free(scene: Node3D) -> void:
	_scene = null
	scene.queue_free()
	await RenderingServer.frame_post_draw
	await RenderingServer.frame_post_draw


func _no_renderer(node: GaussianSplatNode3D, deadline: int, what: String) -> GaussianSplatRenderer:
	while Time.get_ticks_msec() < deadline:
		if not await _no_frame(deadline, what):
			return null
		var renderer: GaussianSplatRenderer = node.get_renderer()
		if renderer != null:
			return renderer
	_check(false, "%s: the node never obtained its shared renderer" % what)
	return null


func _run_node_only_proof() -> bool:
	var deadline := Time.get_ticks_msec() + NO_TIMEOUT_MSEC
	var summary := {}
	_metrics["node_only"] = summary
	# The phase runs at the scenario's 64 x 64 start size: a window shrunk back after a larger phase is clamped by the OS.
	var control_a := OS.get_environment("GODOTGS_TEST_HLOD_SHADOW_OWNER_REQUIRES_SNAPSHOT") == "1"
	summary["control_a_snapshot_gate_env"] = control_a
	# G1-1: the ball.
	var built := _no_scene(_wi_ball(Color(0.2, 0.8, 0.2), 11))
	var node: GaussianSplatNode3D = built["node"]
	var renderer := await _no_renderer(node, deadline, "node only")
	if renderer == null:
		return false
	var g11 := await _no_judge(renderer, WI_INSTANCE_SPLATS, "node only (G1-1)", deadline)
	if g11.is_empty():
		return false
	summary["g1_1"] = g11
	# Forcing control (b): cast_shadow off. The shadow predicate must not hold on any frame.
	node.set_cast_shadow(false)
	var held := 0
	var judged := 0
	for i in range(NO_FRAMES + 5):
		if not await _no_frame(deadline, "node only, cast_shadow off"):
			return false
		var st := _no_stats(renderer, "node only, cast_shadow off")
		if st.is_empty():
			return false
		if i < 5:
			continue # The row sync of the cast flag lands within a frame or two.
		judged += 1
		if _no_shadow_predicate(st, WI_INSTANCE_SPLATS).is_empty():
			held += 1
		summary["no_cast_last"] = {"route_label": str(st["shadow_last_route_label"]), "rastered": int(st["shadow_casters_rastered"]),
				"shadow_caster_frame": int(st["shadow_caster_frame"]), "frame_count": int(st["frame_count"]),
				"hlod_reason": str(st["hlod_reason"])}
	summary["no_cast_predicate_held_frames"] = held
	summary["no_cast_judged_frames"] = judged
	if not _check(not bool(node.get_cast_shadow()), "node only: control (b) not applied (cast_shadow still on)"):
		return false
	if not _check(held == 0, "node only: control (b) cast_shadow off, yet the shadow predicate held on %d of %d frames" % [held, judged]):
		return false
	node.set_cast_shadow(true)
	# A world without an HLOD tree beside the node: dropped, named and counted; the objects keep the route and cast.
	var data := GaussianData.new()
	data.resize(4)
	data.set_positions(PackedVector3Array([Vector3(-3, 0.5, -4), Vector3(-2.5, 0.5, -4), Vector3(-3, 1.0, -4), Vector3(-2.5, 1.0, -4)]))
	data.set_scales(PackedVector3Array([Vector3(0.2, 0.2, 0.05), Vector3(0.2, 0.2, 0.05), Vector3(0.2, 0.2, 0.05), Vector3(0.2, 0.2, 0.05)]))
	var rotations: Array[Quaternion] = [Quaternion(), Quaternion(), Quaternion(), Quaternion()]
	data.set_rotations(rotations)
	data.set_opacities(PackedFloat32Array([0.9, 0.9, 0.9, 0.9]))
	var sh := PackedFloat32Array()
	for i in range(4):
		sh.append_array(_wi_dc(Color(1, 0, 0)))
	data.set_spherical_harmonics(sh)
	# A streamed world without a tree (case C2a): a resident one gets its tree at submission since one-route PR-6 (C2b,
	# _run_resident_auto_tree_proof()) and is drawn, so only a streamed one is still dropped beside the node.
	var plain := _streamed_plain_world(data, "node_only")
	if not _check(plain != null and not plain.has_hlod_tree() and not plain.has_resident_gaussian_data(),
			"node only: the plain world is not a streamed world without an HLOD tree"):
		return false
	var world_node := GaussianSplatWorld3D.new()
	world_node.set_auto_apply_on_ready(false)
	world_node.world = plain
	built["scene"].add_child(world_node)
	world_node.apply_world()
	var dropped_before := int(renderer.get_render_stats().get("hlod_world_producer_dropped_frames", -1))
	var drop := await _no_judge(renderer, WI_INSTANCE_SPLATS, "node + world without a tree", deadline)
	if drop.is_empty():
		return false
	var st_drop := _no_stats(renderer, "node + world without a tree")
	if st_drop.is_empty():
		return false
	drop["world_producer_reason"] = str(st_drop["hlod_world_producer_reason"])
	drop["dropped_frames_delta"] = int(st_drop["hlod_world_producer_dropped_frames"]) - dropped_before
	summary["world_drop"] = drop
	if not _check(str(st_drop["hlod_world_producer_reason"]).begins_with("hlod_world_without_snapshot:"), "node + world without a tree: the dropped world is not named (%s)" % st_drop["hlod_world_producer_reason"]):
		return false
	if not _check(dropped_before >= 0 and int(drop["dropped_frames_delta"]) >= NO_FRAMES, "node + world without a tree: dropped frames counted %s (before %s)" % [drop["dropped_frames_delta"], dropped_before]):
		return false
	# One-route PR-9: an orthographic view (as an editor view) takes the relative route like a perspective one: the
	# objects-only bundle draws its objects there (reason active), no longer through path (c), the GPU-culled canonical copy.
	var camera: Camera3D = built["camera"]
	camera.projection = Camera3D.PROJECTION_ORTHOGONAL
	camera.size = 4.0
	var ortho := {}
	var ortho_pixels := 0
	var ortho_last_reason := "no frame"
	while Time.get_ticks_msec() < deadline:
		if not await _no_frame(deadline, "node only, orthographic view (last reason %s)" % ortho_last_reason):
			return false
		var st := _no_stats(renderer, "node only, orthographic view")
		if st.is_empty():
			return false
		ortho_last_reason = str(st["hlod_reason"])
		if str(st["hlod_reason"]) != "active" or not bool(st["hlod_objects_only"]):
			continue
		var img := get_root().get_texture().get_image()
		if not _check(img != null and not img.is_empty(), "node only, orthographic view: capture missing"):
			return false
		ortho_pixels = 0
		for y in range(img.get_height()):
			for x in range(img.get_width()):
				var c := img.get_pixel(x, y)
				if c.g > 0.3 and c.g > c.r and c.g > c.b:
					ortho_pixels += 1
		ortho = {"hlod_reason": str(st["hlod_reason"]), "objects_only": bool(st["hlod_objects_only"]), "node_pixels": ortho_pixels}
		if ortho_pixels > 0:
			break
	summary["orthographic"] = ortho
	if not _check(not ortho.is_empty() and ortho_pixels > 0, "node only, orthographic view: the objects are not drawn on the relative route (%s)" % str(ortho)):
		return false
	camera.projection = Camera3D.PROJECTION_PERSPECTIVE
	await _no_free(built["scene"])
	# G1-2: the #1565 predicate on a director-backed node scene, unchanged: 9 splats inside the light's view.
	built = _no_scene(_no_card9())
	node = built["node"]
	renderer = await _no_renderer(node, deadline, "moved #1565")
	if renderer == null:
		return false
	var g12 := await _no_judge(renderer, 9, "moved #1565 (G1-2)", deadline)
	if g12.is_empty():
		return false
	summary["g1_2"] = g12
	await _no_free(built["scene"])
	return true


# Light-view demand for object casters (one-route ADR 12.7, PR-4; renderer/hlod_shadow_light_view.h). The gate: a node
# instance BEHIND the camera, outside the main view's frustum and so absent from the main view's draw list, shadows a mesh
# floor the camera sees. An anchor ball in view also casts here; without any on-screen caster the same shadow comes from
# the off-screen route (_run_offscreen_caster_proof). One orthogonal directional pass per frame. Phases, every judged
# frame checked:
#   control   - both balls cast_shadow off: the floor ROIs give the lit reference values;
#   cast      - both cast: the behind ball's floor shadow and the anchor's are darker than the control by SC_MAX_RATIO or
#               more, the lit reference ROI unchanged; the main view drew one object only, yet this frame's pass rastered
#               both balls (2 x WI_INSTANCE_SPLATS) from the light-view list (source hlod_light_view_demand, one admitted
#               object off the main view);
#   main_only - forcing control (GODOTGS_TEST_SHADOW_CASTERS_MAIN_VIEW_ONLY=1, the pre-PR-4 list): the predicate above
#               must hold on no judged frame; the behind ball's shadow is gone and the pass rasters the anchor alone;
#   cap_1     - cap control (GODOTGS_TEST_SHADOW_LIGHT_VIEW_MAX_OBJECTS=1, 2 casters reach the view): the nearer ball (the
#               behind one) casts, the anchor is refused whole and counted (objects_refused == 1 per frame), never dropped
#               silently; its shadow is gone;
#   pan       - the camera turns away from both balls and back: the anchor's frustum flips rebuild no HLOD bundle
#               (asserted after the off-screen proof; owner decision 34).
# The cast phase also pins the pass count of an on-screen caster: one cast pass per frame, none refused.
# An externally set GODOTGS_TEST_SHADOW_CASTERS_MAIN_VIEW_ONLY=1 makes the cast phase run on the old list: the
# route-neutral red run of this gate.
const LV_TIMEOUT_MSEC := 120_000
const LV_FRAMES := 20
const LV_SETTLE_FRAMES := 4 # A runtime switch lands on the next RS frame's light-view list.
const LV_LIGHT_DIR := Vector3(0.0, -1.0, -2.0)
const LV_CAMERA := Vector3(0.0, 3.0, 5.0)
const LV_CAMERA_TARGET := Vector3(0.0, 0.0, -3.0)
const LV_BEHIND_CENTER := Vector3(0.0, 3.5, 9.0) # Behind the camera (it looks toward -Z from z = 5).
const LV_ANCHOR_CENTER := Vector3(2.5, 1.0, -3.0)
const LV_REFERENCE := Vector3(-2.5, 0.0, 0.0)
const LV_MAIN_ONLY_ENV := "GODOTGS_TEST_SHADOW_CASTERS_MAIN_VIEW_ONLY"
const LV_MAX_OBJECTS_ENV := "GODOTGS_TEST_SHADOW_LIGHT_VIEW_MAX_OBJECTS"
const LV_STAT_KEYS := ["frame_count", "hlod_reason", "hlod_objects_only", "hlod_instance_visible_objects",
		"hlod_instance_draw_records", "shadow_caster_frame", "shadow_casters_rastered", "shadow_caster_passes_cast",
		"shadow_caster_last_refusal", "shadow_caster_source", "shadow_last_route_label", "shadow_last_rastered_splats",
		"shadow_caster_light_view_objects", "shadow_caster_light_view_objects_refused",
		"shadow_caster_light_view_splats_refused", "shadow_caster_light_view_objects_off_main",
		"shadow_caster_total_light_view_objects_refused"]


func _lv_floor_point(center: Vector3) -> Vector3:
	var d := LV_LIGHT_DIR.normalized()
	return center + d * (center.y / -d.y)


func _lv_set_env(key: String, value: String) -> void:
	if value.is_empty():
		OS.unset_environment(key)
	else:
		OS.set_environment(key, value)


func _lv_sample(camera: Camera3D, renderer: GaussianSplatRenderer, what: String) -> Dictionary:
	var img := get_root().get_texture().get_image()
	if not _check(img != null and img.get_size() == WI_SIZE, "%s: viewport capture missing" % what):
		return {}
	var out := {}
	var points := {"behind": _lv_floor_point(LV_BEHIND_CENTER), "anchor": _lv_floor_point(LV_ANCHOR_CENTER), "reference": LV_REFERENCE}
	for key in points:
		if not _check(camera.is_position_in_frustum(points[key]), "%s: the %s floor ROI is not in the camera's view" % [what, key]):
			return {}
		var lum := _sc_roi(img, camera.unproject_position(points[key]))
		if not _check(lum >= 0.0, "%s: %s ROI outside the target" % [what, key]):
			return {}
		out[key] = lum
	var st := renderer.get_render_stats()
	for key in LV_STAT_KEYS:
		if not _check(st.has(key), "%s: missing renderer field %s" % [what, key]):
			return {}
	out["stats"] = st
	return out


# The gate predicate on one frame (the empty string when it holds, otherwise why not).
func _lv_cast_predicate(sample: Dictionary, control: Dictionary) -> String:
	var st: Dictionary = sample["stats"]
	if str(st["hlod_reason"]) != "active" or not bool(st["hlod_objects_only"]):
		return "route %s (objects only %s)" % [st["hlod_reason"], st["hlod_objects_only"]]
	if int(st["hlod_instance_visible_objects"]) != 1 or int(st["hlod_instance_draw_records"]) <= 0:
		return "the main view saw %s objects (%s records); only the anchor is in view" % [st["hlod_instance_visible_objects"], st["hlod_instance_draw_records"]]
	if int(st["shadow_caster_frame"]) != int(st["frame_count"]) - 1 or str(st["shadow_last_route_label"]) != "SHADOW_HLOD_SPLAT_CASTERS":
		return "no fresh cast pass (route %s, shadow_caster_frame %s, frame_count %s, last refusal %s)" % [st["shadow_last_route_label"], st["shadow_caster_frame"], st["frame_count"], st["shadow_caster_last_refusal"]]
	if int(st["shadow_last_rastered_splats"]) != 2 * WI_INSTANCE_SPLATS or int(st["shadow_casters_rastered"]) != 2 * WI_INSTANCE_SPLATS:
		return "rastered %s (frame %s), expected both balls (%d)" % [st["shadow_last_rastered_splats"], st["shadow_casters_rastered"], 2 * WI_INSTANCE_SPLATS]
	if str(st["shadow_caster_source"]) != "hlod_light_view_demand" or int(st["shadow_caster_light_view_objects"]) != 2 or int(st["shadow_caster_light_view_objects_off_main"]) != 1 or int(st["shadow_caster_light_view_objects_refused"]) != 0:
		return "light-view list: source %s, objects %s, off main %s, refused %s" % [st["shadow_caster_source"], st["shadow_caster_light_view_objects"], st["shadow_caster_light_view_objects_off_main"], st["shadow_caster_light_view_objects_refused"]]
	var behind := float(sample["behind"]) / float(control["behind"])
	var anchor := float(sample["anchor"]) / float(control["anchor"])
	var reference := float(sample["reference"]) / float(control["reference"])
	if behind > SC_MAX_RATIO:
		return "the ball behind the camera casts no shadow on the visible floor (ROI ratio %.3f > %.2f)" % [behind, SC_MAX_RATIO]
	if anchor > SC_MAX_RATIO:
		return "the anchor ball casts no shadow (ROI ratio %.3f > %.2f)" % [anchor, SC_MAX_RATIO]
	if abs(reference - 1.0) > 1.0 - SC_GONE_RATIO:
		return "the lit reference ROI changed (ratio %.3f): the darkening is not a local shadow" % reference
	return ""


func _lv_ratios(sample: Dictionary, control: Dictionary) -> Dictionary:
	return {"behind": float(sample["behind"]) / float(control["behind"]), "anchor": float(sample["anchor"]) / float(control["anchor"]),
			"reference": float(sample["reference"]) / float(control["reference"])}


func _lv_brief(sample: Dictionary, control: Dictionary) -> Dictionary:
	var st: Dictionary = sample["stats"]
	var out := _lv_ratios(sample, control)
	for key in ["frame_count", "shadow_caster_frame", "shadow_last_route_label", "shadow_last_rastered_splats", "shadow_caster_source",
			"shadow_caster_light_view_objects", "shadow_caster_light_view_objects_refused", "shadow_caster_light_view_splats_refused",
			"shadow_caster_light_view_objects_off_main", "shadow_caster_total_light_view_objects_refused", "hlod_instance_visible_objects",
			"shadow_caster_last_refusal"]:
		out[key] = st[key]
	return out


func _run_light_view_object_proof() -> bool:
	var main_only_before := OS.get_environment(LV_MAIN_ONLY_ENV)
	var cap_before := OS.get_environment(LV_MAX_OBJECTS_ENV)
	var offscreen_off_before := OS.get_environment(OFF_DISABLED_ENV)
	var ok: bool = await _run_light_view_object_proof_body()
	_lv_set_env(LV_MAIN_ONLY_ENV, main_only_before)
	_lv_set_env(LV_MAX_OBJECTS_ENV, cap_before)
	_lv_set_env(OFF_DISABLED_ENV, offscreen_off_before)
	return ok


func _run_light_view_object_proof_body() -> bool:
	var deadline := Time.get_ticks_msec() + LV_TIMEOUT_MSEC
	var summary := {"external_main_only_env": OS.get_environment(LV_MAIN_ONLY_ENV) == "1",
			"external_offscreen_disabled_env": OS.get_environment(OFF_DISABLED_ENV) == "1"}
	_metrics["light_view_objects"] = summary
	var scene := Node3D.new()
	get_root().add_child(scene)
	_scene = scene
	var env := Environment.new()
	env.background_mode = Environment.BG_COLOR
	env.background_color = Color.BLACK
	env.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	env.ambient_light_color = Color.WHITE
	env.ambient_light_energy = 0.08
	var world_env := WorldEnvironment.new()
	world_env.environment = env
	scene.add_child(world_env)
	var camera := Camera3D.new()
	camera.fov = 60.0
	camera.near = 0.1
	camera.far = 60.0
	scene.add_child(camera)
	camera.look_at_from_position(LV_CAMERA, LV_CAMERA_TARGET, Vector3.UP)
	camera.make_current()
	var light := DirectionalLight3D.new()
	light.shadow_enabled = true
	light.light_energy = 0.5
	light.directional_shadow_mode = DirectionalLight3D.SHADOW_ORTHOGONAL # One pass per frame.
	light.directional_shadow_max_distance = 30.0
	scene.add_child(light)
	light.look_at_from_position(Vector3(0.0, 12.0, 0.0), Vector3(0.0, 12.0, 0.0) + LV_LIGHT_DIR.normalized(), Vector3.UP)
	var floor_mesh := PlaneMesh.new()
	floor_mesh.size = Vector2(30.0, 30.0)
	var floor_material := StandardMaterial3D.new()
	floor_material.albedo_color = Color.WHITE
	floor_material.roughness = 1.0
	floor_mesh.material = floor_material
	var floor_node := MeshInstance3D.new()
	floor_node.mesh = floor_mesh
	floor_node.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	scene.add_child(floor_node)
	var behind := GaussianSplatNode3D.new()
	behind.set_splat_asset(_wi_ball(Color(0.8, 0.2, 0.2), 21))
	behind.set_cast_shadow(false)
	behind.position = LV_BEHIND_CENTER
	scene.add_child(behind)
	var anchor := GaussianSplatNode3D.new()
	anchor.set_splat_asset(_wi_ball(Color(0.2, 0.8, 0.2), 22))
	anchor.set_cast_shadow(false)
	anchor.position = LV_ANCHOR_CENTER
	scene.add_child(anchor)
	if not _check(not camera.is_position_in_frustum(LV_BEHIND_CENTER) and camera.is_position_in_frustum(LV_ANCHOR_CENTER), "light-view objects: the scene does not put one ball behind the camera and one in view"):
		return false
	# Warm-up (wall clock): the objects-only route active with the anchor drawn.
	var renderer: GaussianSplatRenderer = null
	var stable := 0
	var last := {}
	while Time.get_ticks_msec() < deadline and stable < 10:
		await RenderingServer.frame_post_draw
		renderer = anchor.get_renderer()
		if renderer == null:
			continue
		last = renderer.get_render_stats()
		if str(last.get("hlod_reason", "")) == "active" and int(last.get("hlod_instance_draw_records", 0)) > 0:
			stable += 1
		else:
			stable = 0
	if not _check(stable >= 10 and renderer == behind.get_renderer(), "light-view objects: the route never became active with one shared renderer (reason=%s)" % last.get("hlod_reason", "MISSING")):
		return false
	# Control: nothing casts.
	var control_samples: Array = []
	for f in range(LV_FRAMES):
		if not await _no_frame(deadline, "light-view objects, control"):
			return false
		var sample := _lv_sample(camera, renderer, "light-view objects, control frame %d" % f)
		if sample.is_empty():
			return false
		control_samples.append(sample)
	var control := {"behind": _sc_mean(control_samples, "behind"), "anchor": _sc_mean(control_samples, "anchor"), "reference": _sc_mean(control_samples, "reference")}
	summary["control"] = control
	if not _check(control["behind"] > 0.1 and control["anchor"] > 0.1 and control["reference"] > 0.1 and control["reference"] < 0.95, "light-view objects: the control floor is unlit or saturated (%s)" % control):
		return false
	behind.set_cast_shadow(true)
	anchor.set_cast_shadow(true)
	# Cast: the gate. Wait (wall clock) for the first frame that holds, then every judged frame must hold.
	var why := "no frame"
	var sample := {}
	while Time.get_ticks_msec() < deadline:
		if not await _no_frame(deadline, "light-view objects, cast"):
			return false
		sample = _lv_sample(camera, renderer, "light-view objects, cast")
		if sample.is_empty():
			return false
		why = _lv_cast_predicate(sample, control)
		summary["cast_wait_last"] = why
		if why.is_empty():
			break
	if not sample.is_empty():
		summary["cast_first"] = _lv_brief(sample, control)
	if not _check(why.is_empty(), "light-view objects (gate): an object behind the camera never shadowed the visible floor: %s" % why):
		return false
	# Non-regression, judged after the off-screen gate below (so a build without the off-screen route fails on the
	# behaviour there, not on a missing field here): an on-screen casting instance keeps the shared renderer on the
	# camera's list, so no pass of this phase takes the off-screen route.
	var cast_phase_first: Dictionary = sample["stats"]
	for f in range(LV_FRAMES):
		if not await _no_frame(deadline, "light-view objects, cast"):
			return false
		sample = _lv_sample(camera, renderer, "light-view objects, cast frame %d" % f)
		if sample.is_empty():
			return false
		why = _lv_cast_predicate(sample, control)
		if not _check(why.is_empty(), "light-view objects (gate) frame %d: %s" % [f, why]):
			return false
	summary["cast_last"] = _lv_brief(sample, control)
	var cast_phase_last: Dictionary = sample["stats"]
	# Non-regression, every build: an on-screen caster gets exactly one splat pass per frame (one orthogonal directional
	# pass), none refused. A base build passes this too, so it pins the pass count of the pre-change engine.
	var cast_passes := int(cast_phase_last["shadow_caster_total_passes_cast"]) - int(cast_phase_first["shadow_caster_total_passes_cast"])
	var cast_refused := int(cast_phase_last["shadow_caster_total_passes_refused"]) - int(cast_phase_first["shadow_caster_total_passes_refused"])
	summary["cast_pass_counts"] = {"frames": LV_FRAMES, "cast": cast_passes, "refused": cast_refused}
	if not _check(cast_passes == LV_FRAMES and cast_refused == 0, "light-view objects, cast: %d passes cast and %d refused over %d frames, expected one cast pass per frame" % [cast_passes, cast_refused, LV_FRAMES]):
		return false
	if not _sc_save(get_root().get_texture().get_image(), "light_view_cast", summary):
		return false
	# Forcing control: the main view's list only (pre-PR-4). The gate predicate must flip on every judged frame.
	_lv_set_env(LV_MAIN_ONLY_ENV, "1")
	var held := 0
	var judged := 0
	for f in range(LV_FRAMES + LV_SETTLE_FRAMES):
		if not await _no_frame(deadline, "light-view objects, main view only"):
			return false
		sample = _lv_sample(camera, renderer, "light-view objects, main view only frame %d" % f)
		if sample.is_empty():
			return false
		if f < LV_SETTLE_FRAMES:
			continue
		judged += 1
		held += 1 if _lv_cast_predicate(sample, control).is_empty() else 0
		var st: Dictionary = sample["stats"]
		var ratios := _lv_ratios(sample, control)
		if not _check(str(st["shadow_caster_source"]) == "hlod_main_view_draw_list", "light-view objects, main view only frame %d: control not applied (source %s)" % [f, st["shadow_caster_source"]]):
			return false
		if not _check(ratios["behind"] >= SC_GONE_RATIO and int(st["shadow_last_rastered_splats"]) == WI_INSTANCE_SPLATS and int(st["shadow_caster_frame"]) == int(st["frame_count"]) - 1, "light-view objects, main view only frame %d: expected the anchor alone and no behind shadow (%s)" % [f, _lv_brief(sample, control)]):
			return false
	_lv_set_env(LV_MAIN_ONLY_ENV, "")
	summary["main_only"] = {"judged": judged, "predicate_held": held, "last": _lv_brief(sample, control)}
	if not _check(judged == LV_FRAMES and held == 0, "light-view objects: the main-view-only control held the gate predicate on %d of %d frames" % [held, judged]):
		return false
	# Cap control: one object per light view, two reach it. The nearer (the behind ball) casts; the anchor is refused and
	# counted on every frame, its shadow gone.
	_lv_set_env(LV_MAX_OBJECTS_ENV, "1")
	var refused_before := -1
	for f in range(LV_FRAMES + LV_SETTLE_FRAMES):
		if not await _no_frame(deadline, "light-view objects, cap 1"):
			return false
		sample = _lv_sample(camera, renderer, "light-view objects, cap 1 frame %d" % f)
		if sample.is_empty():
			return false
		var st: Dictionary = sample["stats"]
		if f < LV_SETTLE_FRAMES:
			refused_before = int(st["shadow_caster_total_light_view_objects_refused"])
			continue
		var ratios := _lv_ratios(sample, control)
		if not _check(int(st["shadow_caster_frame"]) == int(st["frame_count"]) - 1 and str(st["shadow_last_route_label"]) == "SHADOW_HLOD_SPLAT_CASTERS", "light-view objects, cap 1 frame %d: no fresh cast pass (%s)" % [f, _lv_brief(sample, control)]):
			return false
		if not _check(int(st["shadow_caster_light_view_objects"]) == 1 and int(st["shadow_caster_light_view_objects_refused"]) == 1 and int(st["shadow_caster_light_view_splats_refused"]) == WI_INSTANCE_SPLATS and int(st["shadow_last_rastered_splats"]) == WI_INSTANCE_SPLATS, "light-view objects, cap 1 frame %d: the refusal is not counted exactly (%s)" % [f, _lv_brief(sample, control)]):
			return false
		if not _check(ratios["behind"] <= SC_MAX_RATIO and ratios["anchor"] >= SC_GONE_RATIO, "light-view objects, cap 1 frame %d: expected the behind ball admitted and the anchor refused (%s)" % [f, _lv_brief(sample, control)]):
			return false
	var refused_total := int(sample["stats"]["shadow_caster_total_light_view_objects_refused"]) - refused_before
	_lv_set_env(LV_MAX_OBJECTS_ENV, "")
	summary["cap_1"] = {"last": _lv_brief(sample, control), "total_refused_delta": refused_total}
	if not _check(refused_before >= 0 and refused_total >= LV_FRAMES, "light-view objects, cap 1: the lifetime refusal counter moved by %d over %d judged frames" % [refused_total, LV_FRAMES]):
		return false
	# Camera pan (judged after the off-screen gate, so a base build fails on the behaviour there): the anchor leaves the
	# frustum and comes back. Recorded on every build, asserted below.
	var pan := await _off_pan_bundle_builds(camera, renderer)
	summary["pan"] = pan
	if pan.is_empty():
		return false
	if not await _run_offscreen_caster_proof(camera, renderer, behind, anchor, control, summary):
		return false
	# A camera pan flips frustum_culled, which no longer changes the HLOD asset set: no bundle rebuild (owner decision 34).
	if not _check(int(pan["bundle_builds_delta"]) == 0, "camera pan: %d HLOD bundle rebuilds across a frustum leave and enter (%s)" % [int(pan["bundle_builds_delta"]), pan]):
		return false
	# The non-regression recorded in the cast phase above.
	for key in OFF_STAT_KEYS:
		if not _check(cast_phase_first.has(key) and cast_phase_last.has(key), "light-view objects, cast: missing renderer field %s" % key):
			return false
	if not _check(int(cast_phase_last["shadow_offscreen_total_passes"]) == int(cast_phase_first["shadow_offscreen_total_passes"]), "light-view objects, cast: %d passes took the off-screen route while an on-screen instance cast" % [int(cast_phase_last["shadow_offscreen_total_passes"]) - int(cast_phase_first["shadow_offscreen_total_passes"])]):
		return false
	_scene = null
	scene.queue_free()
	await RenderingServer.frame_post_draw
	await RenderingServer.frame_post_draw
	return true


# Off-screen casters (follow-up of one-route PR-4, owner decision 34). Godot's camera cull hands a renderer a shadow pass
# only when one of its on-screen instances casts, and a GaussianSplatNode3D outside the camera frustum hides its
# RenderingServer instance, so the camera cull never names it. The scene cull now also hands every shadow-casting splat
# slot of the scenario; a renderer that no on-screen caster brought takes the off-screen route: its light views draw what
# reaches them, and a view none of its casting rows reaches is skipped and counted. After the light-view proof (the
# behind ball off screen and casting), every judged frame checked:
#   anchor_dark   - the gate: the anchor in view but cast_shadow off. The behind ball shadows the floor (ROI ratio <=
#                   SC_MAX_RATIO) from a fresh pass, exactly one off-screen pass per frame; the anchor's floor stays lit;
#   nothing_shown - the gate with no splat instance in view (the anchor moved behind the camera too): the renderer draws
#                   no main view (frame_count stands still), and still exactly one off-screen pass per RS frame casts;
#   disabled      - forcing control (GODOTGS_TEST_SHADOW_OFFSCREEN_PASS_DISABLED=1, the pre-fix behaviour): the gate
#                   predicate holds on no judged frame and the floor is lit;
#   no_reach      - control (b): the behind ball moved out of the light's reach. The pass is handed, draws nothing and is
#                   counted in shadow_offscreen_passes_no_reach, never as a cast or refused pass;
#   asset_added   - the remaining limit (#1577): an object added while nothing is on screen. Only a main view packs its
#                   splats, so each frame's pass is handed, refused with its reason and counted
#                   (shadow_caster_passes_refused), and draws nothing;
#   asset_removed - that object is gone again. All that is left is packed already, so the pass itself takes the new rows
#                   (#2048): the gate holds again on every frame, without a main view;
#   no_caster     - control (a): the behind ball's cast_shadow off too. No splat instance casts, so no pass at all.
# An externally set GODOTGS_TEST_SHADOW_OFFSCREEN_PASS_DISABLED=1 runs the gate phases without the route: the
# route-neutral red run of this gate.
const OFF_TIMEOUT_MSEC := 120_000
const OFF_DISABLED_ENV := "GODOTGS_TEST_SHADOW_OFFSCREEN_PASS_DISABLED"
const OFF_ANCHOR_HIDDEN := Vector3(-2.5, 3.5, 12.0) # Behind the camera, beside the behind ball.
const OFF_BEHIND_FAR := Vector3(80.0, 3.5, 9.0) # Far outside the orthogonal light view (shadow max distance 30 m).
const OFF_EXTRA_CENTER := Vector3(2.5, 3.5, 12.0) # Behind the camera: an object added while nothing is on screen.
const OFF_PAN_TARGET := Vector3(20.0, 3.0, 5.0) # Looking along +X from LV_CAMERA: neither ball in view.
const OFF_STAT_KEYS := ["shadow_offscreen_frame", "shadow_offscreen_passes", "shadow_offscreen_passes_cast",
		"shadow_offscreen_passes_no_reach", "shadow_offscreen_total_passes", "shadow_offscreen_total_passes_cast",
		"shadow_offscreen_total_passes_no_reach"]


func _off_delta(sample: Dictionary, prev: Dictionary, key: String) -> int:
	return int(sample["stats"][key]) - int(prev["stats"][key])


# The gate on one frame from fields every build exports (the empty string when it holds, otherwise why not): a fresh pass
# rastered the behind ball alone and darkened its floor ROI. `prev` is the previous frame's sample.
func _off_gate_predicate(sample: Dictionary, prev: Dictionary, control: Dictionary, nothing_shown: bool) -> String:
	var st: Dictionary = sample["stats"]
	var passes := _off_delta(sample, prev, "shadow_caster_total_passes_cast")
	if passes != 1:
		return "%d splat passes cast this frame, expected 1 (last refusal %s)" % [passes, st["shadow_caster_last_refusal"]]
	if not nothing_shown and int(st["shadow_caster_frame"]) != int(st["frame_count"]) - 1:
		return "no fresh cast pass (shadow_caster_frame %s, frame_count %s)" % [st["shadow_caster_frame"], st["frame_count"]]
	if str(st["shadow_last_route_label"]) != "SHADOW_HLOD_SPLAT_CASTERS" or int(st["shadow_last_rastered_splats"]) != WI_INSTANCE_SPLATS:
		return "last pass %s rastered %s, expected the behind ball alone (%d)" % [st["shadow_last_route_label"], st["shadow_last_rastered_splats"], WI_INSTANCE_SPLATS]
	var ratios := _lv_ratios(sample, control)
	if ratios["behind"] > SC_MAX_RATIO:
		return "the off-screen ball casts no shadow on the visible floor (ROI ratio %.3f > %.2f)" % [ratios["behind"], SC_MAX_RATIO]
	if ratios["anchor"] < SC_GONE_RATIO:
		return "the non-casting anchor's floor is dark (ROI ratio %.3f)" % ratios["anchor"]
	if abs(ratios["reference"] - 1.0) > 1.0 - SC_GONE_RATIO:
		return "the lit reference ROI changed (ratio %.3f): the darkening is not a local shadow" % ratios["reference"]
	return ""


# The off-screen counters on one frame: `handed` passes given to the off-screen route, of which `cast` drew and `no_reach`
# were skipped for want of a reaching row (deltas of the lifetime totals, and this RS frame's counts when a pass ran).
func _off_counters(sample: Dictionary, prev: Dictionary, handed: int, cast: int, no_reach: int) -> String:
	var st: Dictionary = sample["stats"]
	for key in OFF_STAT_KEYS:
		if not st.has(key):
			return "missing renderer field %s" % key
	var got := [_off_delta(sample, prev, "shadow_offscreen_total_passes"), _off_delta(sample, prev, "shadow_offscreen_total_passes_cast"),
			_off_delta(sample, prev, "shadow_offscreen_total_passes_no_reach")]
	if got != [handed, cast, no_reach]:
		return "off-screen passes handed/cast/no_reach this frame %s, expected %s" % [got, [handed, cast, no_reach]]
	if handed > 0:
		if int(st["shadow_offscreen_frame"]) <= int(prev["stats"]["shadow_offscreen_frame"]):
			return "the off-screen counters did not move to a new RS frame (%s -> %s)" % [prev["stats"]["shadow_offscreen_frame"], st["shadow_offscreen_frame"]]
		var frame := [int(st["shadow_offscreen_passes"]), int(st["shadow_offscreen_passes_cast"]), int(st["shadow_offscreen_passes_no_reach"])]
		if frame != [handed, cast, no_reach]:
			return "this RS frame's off-screen counts %s, expected %s" % [frame, [handed, cast, no_reach]]
	return ""


func _off_brief(sample: Dictionary, control: Dictionary) -> Dictionary:
	var out := _lv_brief(sample, control)
	var st: Dictionary = sample["stats"]
	out["shadow_caster_total_passes_cast"] = st.get("shadow_caster_total_passes_cast", "MISSING")
	for key in OFF_STAT_KEYS:
		out[key] = st.get(key, "MISSING")
	return out


# One gate phase: wait (wall clock) for the first frame that holds, then every judged frame must hold, counters included.
func _off_gate_phase(camera: Camera3D, renderer: GaussianSplatRenderer, control: Dictionary, summary: Dictionary,
		deadline: int, phase: String, nothing_shown: bool) -> bool:
	var what := "off-screen casters, %s" % phase
	var prev := _lv_sample(camera, renderer, what)
	if prev.is_empty():
		return false
	var why := "no frame"
	var sample := {}
	while true:
		await RenderingServer.frame_post_draw
		# The deadline binds the pass: a frame that ended past it is not an observation, and the failure below names the
		# last judged frame's reason.
		if Time.get_ticks_msec() > deadline:
			break
		sample = _lv_sample(camera, renderer, what)
		if sample.is_empty():
			return false
		var reason := _off_gate_predicate(sample, prev, control, nothing_shown)
		summary[phase + "_wait_last"] = reason
		if reason.is_empty():
			summary[phase + "_first"] = _off_brief(sample, control)
			why = ""
			break
		why = reason
		prev = sample
	if not _check(why.is_empty(), "%s (gate): the off-screen caster never shadowed the visible floor: %s" % [what, why]):
		return false
	var main_frame := int(sample["stats"]["frame_count"])
	for f in range(LV_FRAMES):
		prev = sample
		if not await _no_frame(deadline, what):
			return false
		sample = _lv_sample(camera, renderer, "%s frame %d" % [what, f])
		if sample.is_empty():
			return false
		why = _off_gate_predicate(sample, prev, control, nothing_shown)
		if why.is_empty():
			why = _off_counters(sample, prev, 1, 1, 0)
		if why.is_empty() and nothing_shown and int(sample["stats"]["frame_count"]) != main_frame:
			why = "the renderer drew a main view (frame_count %d -> %s): a splat instance is in view" % [main_frame, sample["stats"]["frame_count"]]
		if not _check(why.is_empty(), "%s (gate) frame %d: %s (%s)" % [what, f, why, _off_brief(sample, control)]):
			return false
	summary[phase + "_last"] = _off_brief(sample, control)
	return _sc_save(get_root().get_texture().get_image(), "offscreen_" + phase, summary)


# A control phase: settle, then every judged frame shows a lit floor under the behind ball, no cast splat pass and the
# given off-screen counters. The gate predicate must hold on no judged frame.
func _off_control_phase(camera: Camera3D, renderer: GaussianSplatRenderer, control: Dictionary, summary: Dictionary,
		deadline: int, phase: String, handed: int, no_reach: int, refused := 0) -> bool:
	var what := "off-screen casters, %s" % phase
	for f in range(LV_SETTLE_FRAMES):
		if not await _no_frame(deadline, what):
			return false
	var sample := _lv_sample(camera, renderer, what)
	if sample.is_empty():
		return false
	var held := 0
	for f in range(LV_FRAMES):
		var prev := sample
		if not await _no_frame(deadline, what):
			return false
		sample = _lv_sample(camera, renderer, "%s frame %d" % [what, f])
		if sample.is_empty():
			return false
		held += 1 if _off_gate_predicate(sample, prev, control, true).is_empty() else 0
		var why := _off_counters(sample, prev, handed, 0, no_reach)
		var cast := _off_delta(sample, prev, "shadow_caster_total_passes_cast")
		if why.is_empty() and cast != 0:
			why = "%d splat passes cast" % cast
		var refusals := _off_delta(sample, prev, "shadow_caster_total_passes_refused")
		if why.is_empty() and refusals != refused:
			why = "%d splat passes refused this frame, expected %d" % [refusals, refused]
		if why.is_empty() and refused > 0 and str(sample["stats"]["shadow_caster_last_refusal"]) == "cast":
			why = "a refused pass names no refusal"
		if why.is_empty() and _lv_ratios(sample, control)["behind"] < SC_GONE_RATIO:
			why = "the floor under the behind ball is dark (ROI ratio %.3f)" % _lv_ratios(sample, control)["behind"]
		if not _check(why.is_empty(), "%s frame %d: %s (%s)" % [what, f, why, _off_brief(sample, control)]):
			return false
	summary[phase] = {"predicate_held": held, "last": _off_brief(sample, control)}
	return _check(held == 0, "%s: the control held the gate predicate on %d of %d frames" % [what, held, LV_FRAMES])


func _run_offscreen_caster_proof(camera: Camera3D, renderer: GaussianSplatRenderer, behind: GaussianSplatNode3D,
		anchor: GaussianSplatNode3D, control: Dictionary, summary: Dictionary) -> bool:
	var deadline := Time.get_ticks_msec() + OFF_TIMEOUT_MSEC
	var off := {}
	summary["offscreen"] = off
	anchor.set_cast_shadow(false)
	if not await _off_gate_phase(camera, renderer, control, off, deadline, "anchor_dark", false):
		return false
	anchor.position = OFF_ANCHOR_HIDDEN
	if not _check(not camera.is_position_in_frustum(OFF_ANCHOR_HIDDEN) and not camera.is_position_in_frustum(LV_BEHIND_CENTER), "off-screen casters: a ball is still in the camera's view"):
		return false
	if not await _off_gate_phase(camera, renderer, control, off, deadline, "nothing_shown", true):
		return false
	_lv_set_env(OFF_DISABLED_ENV, "1")
	var ok: bool = await _off_control_phase(camera, renderer, control, off, deadline, "disabled", 1, 0)
	_lv_set_env(OFF_DISABLED_ENV, "")
	if not ok:
		return false
	behind.position = OFF_BEHIND_FAR
	if not await _off_control_phase(camera, renderer, control, off, deadline, "no_reach", 1, 1):
		return false
	behind.position = LV_BEHIND_CENTER
	# The remaining limit (#1577): an object added while no splat instance is on screen has to be packed, which only a main
	# view does. Each frame's off-screen pass is handed and refused, counted with its reason, and draws nothing: never a
	# stale bundle. Once the object is gone, nothing has to be packed: the behind ball casts again (#2048).
	var extra := GaussianSplatNode3D.new()
	extra.set_splat_asset(_wi_ball(Color(0.2, 0.2, 0.8), 23))
	extra.position = OFF_EXTRA_CENTER
	behind.get_parent().add_child(extra)
	if not await _off_control_phase(camera, renderer, control, off, deadline, "asset_added", 1, 0, 1):
		return false
	extra.queue_free()
	if not await _off_gate_phase(camera, renderer, control, off, deadline, "asset_removed", true):
		return false
	behind.set_cast_shadow(false)
	return await _off_control_phase(camera, renderer, control, off, deadline, "no_caster", 0, 0)


# A camera pan: the view turns away until neither ball is in it (the anchor's frustum_culled flips), then back until the
# main view draws again. Returns the HLOD bundle rebuilds across it ({} on failure).
func _off_pan_bundle_builds(camera: Camera3D, renderer: GaussianSplatRenderer) -> Dictionary:
	var deadline := Time.get_ticks_msec() + LV_TIMEOUT_MSEC
	for f in range(LV_SETTLE_FRAMES):
		if not await _no_frame(deadline, "camera pan"):
			return {}
	var before := renderer.get_render_stats()
	if not _check(before.has("hlod_bundle_builds"), "camera pan: missing renderer field hlod_bundle_builds"):
		return {}
	camera.look_at_from_position(LV_CAMERA, OFF_PAN_TARGET, Vector3.UP)
	if not _check(not camera.is_position_in_frustum(LV_ANCHOR_CENTER) and not camera.is_position_in_frustum(LV_BEHIND_CENTER), "camera pan: a ball is still in view"):
		return {}
	for f in range(LV_SETTLE_FRAMES + 4):
		if not await _no_frame(deadline, "camera pan, away"):
			return {}
	camera.look_at_from_position(LV_CAMERA, LV_CAMERA_TARGET, Vector3.UP)
	var stable := 0
	var st := {}
	while stable < LV_SETTLE_FRAMES:
		if not await _no_frame(deadline, "camera pan, back"):
			return {}
		st = renderer.get_render_stats()
		stable = stable + 1 if str(st.get("hlod_reason", "")) == "active" and int(st.get("hlod_instance_draw_records", 0)) > 0 else 0
	return {"bundle_builds_before": int(before["hlod_bundle_builds"]), "bundle_builds_after": int(st["hlod_bundle_builds"]),
			"bundle_builds_delta": int(st["hlod_bundle_builds"]) - int(before["hlod_bundle_builds"])}

# One-route PR-8 (CLN-RT03-1): a world placed by a rigid node transform renders on the HLOD route. Everything in the scene
# (camera, light, floor, world, a node instance) hangs under one pivot, so a rigid pivot transform changes nothing the
# camera sees: the placed world's frames must equal the identity-placed reference frame, its cut, its records and its
# shadow casters exactly, and its image within WT_PIXEL_TOL (float rounding of the placement; see _wt_judge_image). The
# pivot is moved at runtime, which must not rebuild the bundle (rows only). A non-uniform scale refuses, counted.
# Runtime switches (TESTS_ENABLED builds), each of which must turn this proof red:
#   GODOTGS_TEST_WORLD_TRANSFORM_IDENTITY_ONLY=1   the pre-PR-8 predicate (identity only): the placed world refuses;
#   GODOTGS_TEST_WORLD_ROW_IGNORES_TRANSFORM=1     the world's row ignores the transform: the placed image differs;
#   GODOTGS_TEST_WORLD_SHADOW_OFFSETS_NOT_REFORMED=1  a moving world's shadow keeps last frame's offsets.
const WT_TIMEOUT_MSEC := 180_000
const WT_FRAMES := 12
const WT_MOTION_FRAMES := 24
const WT_STABLE_FRAMES := 8
# Per-channel difference that counts a pixel as different, and how many such pixels a placed frame may have. The
# placement moves every position by float rounding only (coordinates near 100 m round to ~1e-5 m, a few 1e-4 px here).
# That flips single texels where a value is a step function of position: the one-pixel row along the shadow outlines
# (shadow-map texel boundaries under PCF) and the silhouettes. Measured on an RTX 3080 (contended): 42-55 pixels, all on
# the slab's shadow edge and the ball's outline. The bound is one such line around every outline in view (slab shadow
# ~4 x 32 px, ball silhouette and shadow ~2 x 2 pi x 10 px: ~256 px, 0.4 % of the target). Anything misplaced moves whole
# surfaces: the forcing controls below differ in thousands of pixels.
const WT_PIXEL_TOL := 2.0 / 255.0
const WT_MAX_DIFF_PIXELS := 256
const WT_REASON := "hlod_world_transform_unsupported"
const WT_STAT_KEYS := ["frame_count", "hlod_reason", "hlod_world_draw_records", "hlod_instance_draw_records",
		"hlod_selected_splats", "hlod_selected_nodes", "hlod_bundle_builds", "hlod_instance_row_reuploads",
		"hlod_world_producer_reason", "hlod_world_transform_refusals_total", "shadow_caster_frame", "shadow_casters_rastered",
		"shadow_caster_passes_cast", "shadow_caster_faces_proven_empty", "shadow_caster_last_refusal", "shadow_caster_source"]


func _wt_pivots() -> Dictionary:
	var t1 := Transform3D(Basis(Vector3(0, 1, 0), 0.6) * Basis(Vector3(1, 0, 0), 0.25), Vector3(37.0, -4.0, -21.5))
	return {
		"T1": t1,
		"I": Transform3D(),
		"T2": Transform3D(Basis(Vector3(0.3, 1.0, 0.2).normalized(), -1.9), Vector3(-120.0, 8.0, 64.0)),
		"S": Transform3D(Basis(Vector3(0, 1, 0), 0.4).scaled(Vector3(1.5, 1.5, 1.5)), Vector3(10.0, 0.0, 5.0)),
		"NU": Transform3D(t1.basis * Basis.from_scale(Vector3(1.0, 2.0, 1.0)), t1.origin),
	}


func _wt_stats(renderer: GaussianSplatRenderer, what: String) -> Dictionary:
	var st := renderer.get_render_stats()
	for key in WT_STAT_KEYS:
		if not _check(st.has(key), "%s: missing renderer field %s" % [what, key]):
			return {}
	return st


func _wt_placed(st: Dictionary) -> bool:
	return str(st["hlod_reason"]) == "active" and int(st["hlod_world_draw_records"]) > 0 and int(st["hlod_instance_draw_records"]) > 0


# The floor ROIs of the slab's shadow and of the lit reference, in pivot space, seen through the (pivoted) camera.
func _wt_rois(img: Image, camera: Camera3D, pivot: Node3D, what: String) -> Dictionary:
	var out := {}
	var points := {"slab": _sc_floor_point(SC_SLAB_CENTER), "reference": SC_REFERENCE}
	for key in points:
		var p: Vector3 = pivot.global_transform * points[key]
		if not _check(camera.is_position_in_frustum(p), "%s: the %s ROI is not in view" % [what, key]):
			return {}
		var lum := _sc_roi(img, camera.unproject_position(p))
		if not _check(lum >= 0.0, "%s: %s ROI outside the target" % [what, key]):
			return {}
		out[key] = lum
	return out


func _wt_diff(a: Image, b: Image) -> Dictionary:
	var over := 0
	var max_diff := 0.0
	var sum := 0.0
	for y in range(a.get_height()):
		for x in range(a.get_width()):
			var pa := a.get_pixel(x, y)
			var pb := b.get_pixel(x, y)
			var d: float = max(abs(pa.r - pb.r), max(abs(pa.g - pb.g), abs(pa.b - pb.b)))
			max_diff = max(max_diff, d)
			sum += d
			if d > WT_PIXEL_TOL:
				over += 1
	return {"pixels_over_tol": over, "max_channel_diff": max_diff, "mean_channel_diff": sum / float(a.get_width() * a.get_height())}


# Pump (wall clock bound) until `p_until` holds on WT_STABLE_FRAMES consecutive frames. A frame counts only if it ended
# within the deadline (tests/AGENTS.md: the deadline binds the pass); a frame that ended past it fails the settle.
func _wt_settle(renderer: GaussianSplatRenderer, deadline: int, what: String, p_until: Callable) -> Dictionary:
	var stable := 0
	var st := {}
	while stable < WT_STABLE_FRAMES:
		await RenderingServer.frame_post_draw
		if not _check(Time.get_ticks_msec() < deadline, "%s: deadline passed before %d consecutive settled frames (%d so far; reason %s)" % [what, WT_STABLE_FRAMES, stable, st.get("hlod_reason", "MISSING")]):
			return {}
		st = renderer.get_render_stats()
		stable = stable + 1 if p_until.call(st) else 0
	if not _check(stable >= WT_STABLE_FRAMES, "%s: never settled (reason %s, world records %s, producer %s)" % [what, st.get("hlod_reason", "MISSING"), st.get("hlod_world_draw_records", "MISSING"), st.get("hlod_world_producer_reason", "MISSING")]):
		return {}
	return st


# WT_FRAMES judged frames of a placed (or reference) phase: the route active with both producers, a fresh cast pass and
# the slab's shadow on the floor. Returns the last frame's image, stats and the per-pass caster count.
func _wt_measure(renderer: GaussianSplatRenderer, camera: Camera3D, pivot: Node3D, control: Dictionary, deadline: int, what: String) -> Dictionary:
	var out := {}
	var casters_per_pass := -1
	for f in range(WT_FRAMES):
		await RenderingServer.frame_post_draw
		var w := "%s frame %d" % [what, f]
		if not _check(Time.get_ticks_msec() < deadline, "%s: deadline" % w):
			return {}
		var img := get_root().get_texture().get_image()
		if not _check(img != null and img.get_size() == WI_SIZE, "%s: viewport capture missing" % w):
			return {}
		var st := _wt_stats(renderer, w)
		if st.is_empty():
			return {}
		if not _check(_wt_placed(st), "%s: not on the HLOD route with the world and the object (reason %s, world records %s, producer %s)" % [w, st["hlod_reason"], st["hlod_world_draw_records"], st["hlod_world_producer_reason"]]):
			return {}
		if not _check(int(st["shadow_caster_frame"]) == int(st["frame_count"]) - 1 and str(st["shadow_caster_source"]) == "hlod_light_view_demand", "%s: no fresh cast pass (last refusal %s)" % [w, st["shadow_caster_last_refusal"]]):
			return {}
		var casters := _sc_casters_per_casting_pass(st, w)
		if casters < 0:
			return {}
		if not _check(casters_per_pass < 0 or casters == casters_per_pass, "%s: casters per pass changed within the phase (%d, then %d)" % [w, casters_per_pass, casters]):
			return {}
		casters_per_pass = casters
		var rois := _wt_rois(img, camera, pivot, w)
		if rois.is_empty():
			return {}
		var slab_ratio := float(rois["slab"]) / float(control["slab"])
		var reference_ratio := float(rois["reference"]) / float(control["reference"])
		if not _check(slab_ratio <= SC_MAX_RATIO, "%s: the placed world casts no shadow on the floor (ROI ratio %.3f > %.2f)" % [w, slab_ratio, SC_MAX_RATIO]):
			return {}
		if not _check(abs(reference_ratio - 1.0) <= 1.0 - SC_GONE_RATIO, "%s: the lit reference ROI changed (ratio %.3f)" % [w, reference_ratio]):
			return {}
		out = {"image": img, "stats": st, "casters_per_pass": casters, "slab_ratio": slab_ratio, "reference_ratio": reference_ratio}
	return out


# The placed frame against the identity-placed reference: the same cut, records and casters exactly, the image within
# WT_PIXEL_TOL on all but WT_MAX_DIFF_PIXELS pixels.
func _wt_judge(phase: Dictionary, reference: Dictionary, what: String, summary: Dictionary) -> bool:
	var a: Dictionary = phase["stats"]
	var b: Dictionary = reference["stats"]
	var diff := _wt_diff(phase["image"], reference["image"])
	summary[what] = {"diff": diff, "world_draw_records": a["hlod_world_draw_records"], "selected_splats": a["hlod_selected_splats"],
			"selected_nodes": a["hlod_selected_nodes"], "instance_draw_records": a["hlod_instance_draw_records"],
			"casters_per_pass": phase["casters_per_pass"], "slab_ratio": phase["slab_ratio"], "bundle_builds": a["hlod_bundle_builds"],
			"row_reuploads": a["hlod_instance_row_reuploads"]}
	for key in ["hlod_world_draw_records", "hlod_selected_splats", "hlod_selected_nodes", "hlod_instance_draw_records"]:
		if not _check(int(a[key]) == int(b[key]), "%s: %s %s, the identity-placed reference %s" % [what, key, a[key], b[key]]):
			return false
	if not _check(int(phase["casters_per_pass"]) == int(reference["casters_per_pass"]), "%s: %s casters per pass, the reference %s" % [what, phase["casters_per_pass"], reference["casters_per_pass"]]):
		return false
	var path := "user://hlod_world_transform_%s.png" % what
	if not _check(phase["image"].save_png(path) == OK, "%s: cannot preserve the capture" % what):
		return false
	summary[what]["image"] = ProjectSettings.globalize_path(path)
	return _check(int(diff["pixels_over_tol"]) <= WT_MAX_DIFF_PIXELS, "%s: %d pixels differ from the identity-placed reference by more than %.4f (max %.4f, allowed %d)" % [what, diff["pixels_over_tol"], WT_PIXEL_TOL, diff["max_channel_diff"], WT_MAX_DIFF_PIXELS])


func _run_world_transform_proof() -> bool:
	var deadline := Time.get_ticks_msec() + WT_TIMEOUT_MSEC
	var pivots := _wt_pivots()
	var world := _sc_slab(false)
	if not _check(world != null, "world transform: slab world bake failed"):
		return false
	get_root().size = WI_SIZE
	var scene := Node3D.new()
	get_root().add_child(scene)
	_scene = scene
	var env := Environment.new()
	env.background_mode = Environment.BG_COLOR
	env.background_color = Color.BLACK
	env.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	env.ambient_light_color = Color.WHITE
	env.ambient_light_energy = 0.08
	var world_env := WorldEnvironment.new()
	world_env.environment = env
	scene.add_child(world_env)
	var pivot := Node3D.new()
	pivot.transform = pivots["T1"] # Submitted already placed (the submission path); later phases move it (the runtime path).
	scene.add_child(pivot)
	var camera := Camera3D.new()
	camera.fov = 60.0
	camera.near = 0.1
	camera.far = 100.0
	pivot.add_child(camera)
	camera.transform = Transform3D(Basis.looking_at(-Vector3(0.0, 10.0, 10.0), Vector3.UP), Vector3(0.0, 10.0, 10.0))
	camera.make_current()
	var light := DirectionalLight3D.new()
	light.shadow_enabled = true
	light.light_energy = 0.5
	light.directional_shadow_max_distance = 40.0
	pivot.add_child(light)
	light.transform = Transform3D(Basis.looking_at(SC_LIGHT_DIR.normalized(), Vector3.FORWARD), Vector3(0.0, 10.0, 0.0))
	var floor_mesh := PlaneMesh.new()
	floor_mesh.size = Vector2(24.0, 24.0)
	var floor_material := StandardMaterial3D.new()
	floor_material.albedo_color = Color.WHITE
	floor_material.roughness = 1.0
	floor_mesh.material = floor_material
	var floor_node := MeshInstance3D.new()
	floor_node.mesh = floor_mesh
	floor_node.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	pivot.add_child(floor_node)
	var world_node := GaussianSplatWorld3D.new()
	world_node.set_auto_apply_on_ready(false)
	world_node.world = world
	world_node.set_hlod_tau_px(0.5)
	world_node.set_cast_shadow(false)
	pivot.add_child(world_node)
	world_node.apply_world()
	var ball := GaussianSplatNode3D.new()
	ball.set_splat_asset(_wi_ball(Color(0.2, 0.8, 0.2), 11))
	ball.set_cast_shadow(false)
	ball.position = SC_BALL_CENTER
	pivot.add_child(ball)
	var summary := {}
	_metrics["world_transform"] = summary
	var renderer: GaussianSplatRenderer = null
	while renderer == null:
		await RenderingServer.frame_post_draw
		if not _check(Time.get_ticks_msec() < deadline, "world transform: deadline passed before the world had a renderer"):
			return false
		renderer = world_node.get_renderer()
	if not _check(renderer != null, "world transform: no renderer"):
		return false
	var placed := func(st: Dictionary) -> bool: return _wt_placed(st)
	# T1 from the start: the world must take the HLOD route placed (on the base it refuses with WT_REASON).
	var st := await _wt_settle(renderer, deadline, "world transform T1 warm-up", placed)
	if st.is_empty():
		return false
	if not _check(not str(st["hlod_world_producer_reason"]).contains(WT_REASON), "world transform T1: %s" % st["hlod_world_producer_reason"]):
		return false
	# Control: the world casts nothing (same pixels in every pivoted phase: the camera moves with the floor).
	var control := {"slab": 0.0, "reference": 0.0}
	for f in range(WT_FRAMES):
		await RenderingServer.frame_post_draw
		if not _check(Time.get_ticks_msec() < deadline, "world transform control frame %d: deadline" % f):
			return false
		var rois := _wt_rois(get_root().get_texture().get_image(), camera, pivot, "world transform control frame %d" % f)
		if rois.is_empty():
			return false
		control["slab"] += float(rois["slab"]) / WT_FRAMES
		control["reference"] += float(rois["reference"]) / WT_FRAMES
	summary["control"] = control
	if not _check(control["slab"] > 0.1 and control["reference"] > 0.1 and control["reference"] < 0.95, "world transform: the control floor is unlit or saturated (%s)" % control):
		return false
	world_node.set_cast_shadow(true)
	st = await _wt_settle(renderer, deadline, "world transform T1 casting", placed)
	if st.is_empty():
		return false
	var t1 := await _wt_measure(renderer, camera, pivot, control, deadline, "world transform T1")
	if t1.is_empty():
		return false
	# The identity-placed reference, reached by moving the pivot at runtime.
	pivot.transform = pivots["I"]
	st = await _wt_settle(renderer, deadline, "world transform I", placed)
	if st.is_empty():
		return false
	var ref := await _wt_measure(renderer, camera, pivot, control, deadline, "world transform I")
	if ref.is_empty():
		return false
	var ref_path := "user://hlod_world_transform_I.png"
	if not _check(ref["image"].save_png(ref_path) == OK, "world transform: cannot preserve the reference capture"):
		return false
	summary["reference"] = {"world_draw_records": ref["stats"]["hlod_world_draw_records"], "selected_splats": ref["stats"]["hlod_selected_splats"],
			"casters_per_pass": ref["casters_per_pass"], "bundle_builds": ref["stats"]["hlod_bundle_builds"],
			"image": ProjectSettings.globalize_path(ref_path)}
	if not _wt_judge(t1, ref, "T1", summary):
		return false
	pivot.transform = pivots["T2"]
	st = await _wt_settle(renderer, deadline, "world transform T2", placed)
	if st.is_empty():
		return false
	var t2 := await _wt_measure(renderer, camera, pivot, control, deadline, "world transform T2")
	if t2.is_empty() or not _wt_judge(t2, ref, "T2", summary):
		return false
	# Continuous motion: a new pivot every frame. Every frame must still equal the reference, shadows included (the light
	# views draw the previous main view's world records re-formed for the current row).
	var builds_before_motion := int(t2["stats"]["hlod_bundle_builds"])
	var reuploads_before_motion := int(t2["stats"]["hlod_instance_row_reuploads"])
	var motion_worst := {"pixels_over_tol": -1}
	for f in range(WT_MOTION_FRAMES):
		pivot.transform = Transform3D(Basis(Vector3(0, 1, 0), 0.05 * f) * Basis(Vector3(1, 0, 0), 0.02 * f), Vector3(0.75 * f, 0.1 * f, -0.5 * f))
		await RenderingServer.frame_post_draw
		var w := "world transform motion frame %d" % f
		if not _check(Time.get_ticks_msec() < deadline, "%s: deadline" % w):
			return false
		var mst := _wt_stats(renderer, w)
		if mst.is_empty():
			return false
		if not _check(_wt_placed(mst), "%s: not on the HLOD route with the world (reason %s)" % [w, mst["hlod_reason"]]):
			return false
		var diff := _wt_diff(get_root().get_texture().get_image(), ref["image"])
		if int(diff["pixels_over_tol"]) > int(motion_worst["pixels_over_tol"]):
			motion_worst = diff.duplicate()
			motion_worst["frame"] = f
		if not _check(int(diff["pixels_over_tol"]) <= WT_MAX_DIFF_PIXELS, "%s: %d pixels differ from the identity-placed reference (max %.4f, allowed %d): the moving world or its shadow is stale" % [w, diff["pixels_over_tol"], diff["max_channel_diff"], WT_MAX_DIFF_PIXELS]):
			return false
	var mst_end := _wt_stats(renderer, "world transform motion end")
	if mst_end.is_empty():
		return false
	summary["motion"] = {"frames": WT_MOTION_FRAMES, "worst": motion_worst,
			"bundle_builds_delta": int(mst_end["hlod_bundle_builds"]) - builds_before_motion,
			"row_reuploads_delta": int(mst_end["hlod_instance_row_reuploads"]) - reuploads_before_motion}
	# A moving world re-uploads its rows; it never rebuilds the bundle (T1 -> I -> T2 -> motion).
	if not _check(int(mst_end["hlod_bundle_builds"]) == int(t1["stats"]["hlod_bundle_builds"]), "world transform: the bundle was rebuilt by a move (%d builds at T1, %d after the motion; last rebuild %s at renderer frame %s, T1 measured up to frame %s)" % [t1["stats"]["hlod_bundle_builds"], mst_end["hlod_bundle_builds"], mst_end.get("hlod_last_rebuild_reason", "MISSING"), mst_end.get("hlod_last_rebuild_frame", "MISSING"), t1["stats"]["frame_count"]]):
		return false
	if not _check(int(mst_end["hlod_instance_row_reuploads"]) - reuploads_before_motion >= WT_MOTION_FRAMES - 1, "world transform: %d row re-uploads over %d moved frames: a move was not picked up" % [int(mst_end["hlod_instance_row_reuploads"]) - reuploads_before_motion, WT_MOTION_FRAMES]):
		return false
	# A uniform scale is placed too (no image equivalence: Godot's shadow cascades are sized in absolute units).
	pivot.transform = pivots["S"]
	st = await _wt_settle(renderer, deadline, "world transform S", placed)
	if st.is_empty():
		return false
	var scaled := await _wt_measure(renderer, camera, pivot, control, deadline, "world transform S")
	if scaled.is_empty():
		return false
	summary["S"] = {"world_draw_records": scaled["stats"]["hlod_world_draw_records"], "slab_ratio": scaled["slab_ratio"],
			"bundle_builds": scaled["stats"]["hlod_bundle_builds"]}
	# Non-uniform scale: refused, with the reason and the counter, and the world draws nothing on the route.
	var refusals_before := int(scaled["stats"]["hlod_world_transform_refusals_total"])
	pivot.transform = pivots["NU"]
	var refused := func(s: Dictionary) -> bool:
		return int(s["hlod_world_draw_records"]) == 0 and (str(s["hlod_reason"]).contains(WT_REASON) or str(s["hlod_world_producer_reason"]).contains(WT_REASON))
	st = await _wt_settle(renderer, deadline, "world transform NU", refused)
	if st.is_empty():
		return false
	var refusal_delta := int(st["hlod_world_transform_refusals_total"]) - refusals_before
	summary["NU"] = {"hlod_reason": st["hlod_reason"], "producer_reason": st["hlod_world_producer_reason"], "refusals_delta": refusal_delta,
			"bundle_builds": st["hlod_bundle_builds"]}
	if not _check(refusal_delta == 1, "world transform NU: the refusal counter moved by %d (expected 1)" % refusal_delta):
		return false
	# Back to a rigid transform: the world resubmits and is placed again, equal to the reference.
	pivot.transform = pivots["T1"]
	st = await _wt_settle(renderer, deadline, "world transform T1 again", placed)
	if st.is_empty():
		return false
	var again := await _wt_measure(renderer, camera, pivot, control, deadline, "world transform T1 again")
	if again.is_empty() or not _wt_judge(again, ref, "T1_again", summary):
		return false
	summary["rebuilds"] = {"at_T1": t1["stats"]["hlod_bundle_builds"], "after_motion": mst_end["hlod_bundle_builds"],
			"at_S": scaled["stats"]["hlod_bundle_builds"], "at_NU": summary["NU"]["bundle_builds"], "at_T1_again": again["stats"]["hlod_bundle_builds"]}
	# The object leaves the camera frustum and comes back (it moves aside; the world, the camera and every asset stay).
	# Its HLOD row and asset stay (one-route PR-4), so the bundle must not be rebuilt: a frustum flip changes only the
	# canonical consumers. A move can trigger the same flip for one frame when a node tests stale bounds.
	var builds_before_turn := int(again["stats"]["hlod_bundle_builds"])
	var ball_rest := ball.position
	ball.position = ball_rest + Vector3(25.0, 0.0, 0.0)
	var ball_left := func(s: Dictionary) -> bool: return int(s["hlod_world_draw_records"]) > 0 and int(s.get("hlod_instance_visible_objects", -1)) == 0
	st = await _wt_settle(renderer, deadline, "world transform: object out of the camera frustum", ball_left)
	if st.is_empty():
		return false
	if not _check(not camera.is_position_in_frustum(ball.global_position), "world transform: the camera still sees the moved object (no frustum flip to test)"):
		return false
	ball.position = ball_rest
	var ball_back := func(s: Dictionary) -> bool: return _wt_placed(s) and int(s.get("hlod_instance_visible_objects", -1)) == 1
	st = await _wt_settle(renderer, deadline, "world transform: object back in the camera frustum", ball_back)
	if st.is_empty():
		return false
	summary["frustum_turn"] = {"bundle_builds_before": builds_before_turn, "bundle_builds_after": st["hlod_bundle_builds"],
			"last_rebuild_reason": st.get("hlod_last_rebuild_reason", "MISSING"), "last_rebuild_frame": st.get("hlod_last_rebuild_frame", "MISSING")}
	if not _check(int(st["hlod_bundle_builds"]) == builds_before_turn, "world transform: an object leaving and re-entering the camera frustum rebuilt the bundle (%d builds before, %d after; last rebuild %s at renderer frame %s)" % [builds_before_turn, st["hlod_bundle_builds"], st.get("hlod_last_rebuild_reason", "MISSING"), st.get("hlod_last_rebuild_frame", "MISSING")]):
		return false
	_scene = null
	scene.queue_free()
	await RenderingServer.frame_post_draw
	await RenderingServer.frame_post_draw
	return true


# PR-8 review (Codex P2 on #1579): off the HLOD route a world is drawn at its authored positions whatever its node
# transform, so its culling bounds must stay there too. A world without an HLOD tree (never on the HLOD route) is moved
# 200 m at runtime while the camera keeps looking at its authored payload: it must keep drawing. If the render
# instance's AABB followed the node, RendererSceneCull would cull it and the slab would vanish.
const WB_TIMEOUT_MSEC := 60_000
const WB_FRAMES := 12
const WB_MIN_PIXELS := 200 # The slab covers a few thousand pixels of the 256 x 256 target.


func _wb_slab_pixels() -> int:
	var img := get_root().get_texture().get_image()
	if img == null:
		return -1
	var count := 0
	for y in range(img.get_height()):
		for x in range(img.get_width()):
			var c := img.get_pixel(x, y)
			if c.r > 0.05 or c.g > 0.05 or c.b > 0.05:
				count += 1
	return count


func _run_world_canonical_bounds_proof() -> bool:
	var deadline := Time.get_ticks_msec() + WB_TIMEOUT_MSEC
	get_root().size = WI_SIZE
	var n := 48
	var data := GaussianData.new()
	data.resize(n * n)
	var pos := PackedVector3Array()
	var sc := PackedVector3Array()
	var rot: Array[Quaternion] = []
	var op := PackedFloat32Array()
	var sh := PackedFloat32Array()
	var grey := _wi_dc(Color(0.7, 0.7, 0.7))
	for iz in range(n):
		for ix in range(n):
			pos.append(Vector3(-1.5 + 3.0 * (ix + 0.5) / n, -1.5 + 3.0 * (iz + 0.5) / n, -6.0))
			sc.append(Vector3(0.05, 0.05, 0.01))
			rot.append(Quaternion())
			op.append(0.97)
			sh.append_array(grey)
	data.set_positions(pos)
	data.set_scales(sc)
	data.set_rotations(rot)
	data.set_opacities(op)
	data.set_spherical_harmonics(sh)
	# In memory, but with an animation state machine: no automatic tree, so it is drawn from memory, off the HLOD route.
	data.set_animation_state_machine(GaussianAnimationStateMachine.new())
	var world := GaussianSplatWorld.new()
	world.gaussian_data = data
	if not _check(not world.has_hlod_tree() and world.has_resident_gaussian_data(),
			"canonical bounds: the world is not a resident world without an HLOD tree"):
		return false
	var scene := Node3D.new()
	get_root().add_child(scene)
	_scene = scene
	var camera := Camera3D.new()
	camera.fov = 60.0
	camera.near = 0.1
	camera.far = 100.0
	scene.add_child(camera)
	camera.make_current()
	var world_node := GaussianSplatWorld3D.new()
	world_node.set_auto_apply_on_ready(false)
	world_node.world = world
	scene.add_child(world_node)
	world_node.apply_world()
	var summary := {}
	_metrics["world_canonical_bounds"] = summary
	var stable := 0
	var pixels := 0
	var renderer: GaussianSplatRenderer = null
	while stable < WB_FRAMES:
		await RenderingServer.frame_post_draw
		if not _check(Time.get_ticks_msec() < deadline, "canonical bounds: deadline passed before %d consecutive drawn frames (%d so far, %d pixels)" % [WB_FRAMES, stable, pixels]):
			return false
		renderer = world_node.get_renderer()
		pixels = _wb_slab_pixels()
		stable = stable + 1 if renderer != null and pixels >= WB_MIN_PIXELS else 0
	summary["unmoved_pixels"] = pixels
	if not _check(stable >= WB_FRAMES, "canonical bounds: the unmoved tree-less world never drew (%d pixels)" % pixels):
		return false
	var st := renderer.get_render_stats()
	summary["route_reason"] = st.get("hlod_reason", "MISSING")
	if not _check(int(st.get("hlod_world_draw_records", 0)) == 0, "canonical bounds: the tree-less world is on the HLOD route (%s)" % st.get("hlod_reason", "MISSING")):
		return false
	# Moved far away at runtime: the payload stays where it was authored, so the camera still sees it.
	world_node.position = Vector3(0.0, 0.0, 200.0)
	var min_pixels := 1 << 30
	for f in range(WB_FRAMES + 4):
		await RenderingServer.frame_post_draw
		if not _check(Time.get_ticks_msec() < deadline, "canonical bounds: deadline"):
			return false
		if f < 4:
			continue # The move reaches the render instance within a frame or two.
		min_pixels = min(min_pixels, _wb_slab_pixels())
	summary["moved_min_pixels"] = min_pixels
	if not _check(min_pixels >= WB_MIN_PIXELS, "canonical bounds: the world off the HLOD route vanished after a runtime move (%d pixels): its culling bounds followed the node, its payload did not" % min_pixels):
		return false
	_scene = null
	scene.queue_free()
	await RenderingServer.frame_post_draw
	await RenderingServer.frame_post_draw
	return true


# Saves a world without an HLOD tree as the generic ResourceSaver does (a streamable v3 file) and loads it back with a
# file-backed payload: a streamed world without a tree (one-route case C2a), which no route draws.
func _streamed_plain_world(data: GaussianData, tag: String) -> GaussianSplatWorld:
	var plain := GaussianSplatWorld.new()
	plain.gaussian_data = data
	var path := _world_path("plain_streamed_" + tag)
	if ResourceSaver.save(plain, path) != OK:
		return null
	return ResourceLoader.load(path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE) as GaussianSplatWorld


# One-route PR-6 (owner decision OD-1, case C2b): a resident world without an HLOD tree gets an in-core rule-1 tree when
# it submits and draws on the HLOD route with its world records; the resource itself keeps no tree. Red with
# GODOTGS_TEST_RESIDENT_AUTO_TREE_OFF=1 (test builds): the world then stays off the route and draws no world records.
const AT_TIMEOUT_MSEC := 60_000
const AT_FRAMES := 12


func _run_resident_auto_tree_proof() -> bool:
	var deadline := Time.get_ticks_msec() + AT_TIMEOUT_MSEC
	get_root().size = WI_SIZE
	var n := 48
	var data := GaussianData.new()
	data.resize(n * n)
	var pos := PackedVector3Array()
	var sc := PackedVector3Array()
	var rot: Array[Quaternion] = []
	var op := PackedFloat32Array()
	var sh := PackedFloat32Array()
	var grey := _wi_dc(Color(0.7, 0.7, 0.7))
	for iz in range(n):
		for ix in range(n):
			pos.append(Vector3(-1.5 + 3.0 * (ix + 0.5) / n, -1.5 + 3.0 * (iz + 0.5) / n, -6.0))
			sc.append(Vector3(0.05, 0.05, 0.01))
			rot.append(Quaternion())
			op.append(0.97)
			sh.append_array(grey)
	data.set_positions(pos)
	data.set_scales(sc)
	data.set_rotations(rot)
	data.set_opacities(op)
	data.set_spherical_harmonics(sh)
	var world := GaussianSplatWorld.new()
	world.gaussian_data = data # Resident, no HLOD tree.
	if not _check(not world.has_hlod_tree() and world.has_resident_gaussian_data(), "auto tree: the fixture is not a resident world without a tree"):
		return false
	var summary := {}
	_metrics["resident_auto_tree"] = summary
	var scene := Node3D.new()
	get_root().add_child(scene)
	_scene = scene
	var camera := Camera3D.new()
	camera.fov = 60.0
	camera.near = 0.1
	camera.far = 100.0
	scene.add_child(camera)
	camera.make_current()
	var world_node := GaussianSplatWorld3D.new()
	world_node.set_auto_apply_on_ready(false)
	world_node.world = world
	scene.add_child(world_node)
	var renderer: GaussianSplatRenderer = null
	var builds_before := -1
	var refusals_before := -1
	var probe := world_node.get_renderer()
	if probe != null:
		var st0 := probe.get_render_stats()
		builds_before = int(st0.get("hlod_auto_tree_builds_total", -1))
		refusals_before = int(st0.get("hlod_auto_tree_refusals_total", -1))
	world_node.apply_world()
	var stable := 0
	var pixels := 0
	var st := {}
	while stable < AT_FRAMES:
		await RenderingServer.frame_post_draw
		if not _check(Time.get_ticks_msec() < deadline, "auto tree: deadline passed before %d consecutive HLOD frames (%d so far; reason=%s world_records=%s pixels=%d)" % [
				AT_FRAMES, stable, st.get("hlod_reason", "MISSING"), st.get("hlod_world_draw_records", "MISSING"), pixels]):
			return false
		renderer = world_node.get_renderer()
		if renderer == null:
			stable = 0
			continue
		st = renderer.get_render_stats()
		pixels = _wb_slab_pixels()
		var on_route := str(st.get("hlod_reason", "")) == "active" and int(st.get("hlod_world_draw_records", 0)) > 0
		stable = stable + 1 if on_route and pixels >= WB_MIN_PIXELS and renderer.has_rendered_content() else 0
	summary["hlod_reason"] = str(st.get("hlod_reason", "MISSING"))
	summary["hlod_world_draw_records"] = int(st.get("hlod_world_draw_records", -1))
	summary["hlod_selected_nodes"] = int(st.get("hlod_selected_nodes", -1))
	summary["pixels"] = pixels
	summary["builds_total"] = int(st.get("hlod_auto_tree_builds_total", -1))
	summary["refusals_total"] = int(st.get("hlod_auto_tree_refusals_total", -1))
	summary["builds_before"] = builds_before
	summary["last_build_usec"] = int(st.get("hlod_auto_tree_last_build_usec", -1))
	if not _check(builds_before >= 0 and int(summary["builds_total"]) >= builds_before + 1,
			"auto tree: hlod_auto_tree_builds_total did not count the bake (%s -> %s)" % [builds_before, summary["builds_total"]]):
		return false
	if not _check(refusals_before >= 0 and int(summary["refusals_total"]) == refusals_before,
			"auto tree: a refusal was counted (%s -> %s)" % [refusals_before, summary["refusals_total"]]):
		return false
	# The resource itself is not modified: still no tree over the same resident payload.
	if not _check(not world.has_hlod_tree() and world.gaussian_data == data and world.has_resident_gaussian_data(),
			"auto tree: the submitted world resource was modified"):
		return false
	if not await _run_resident_edit_proof(world_node, renderer, data, sh, n, summary):
		return false
	# One-route PR-7 (OD-3) on the automatic tree: LOD off draws the auto tree's leaves cut on the HLOD route - every source
	# splat (the in-core tree's leaves hold the source payload), no parent. Own wall-clock bound, checked after each frame.
	var lod_off_deadline := Time.get_ticks_msec() + AT_TIMEOUT_MSEC
	world_node.set_lod_enabled(false)
	var lod_off_stats := {}
	while true:
		await RenderingServer.frame_post_draw
		if not _check(Time.get_ticks_msec() < lod_off_deadline, "auto tree, LOD off: no leaves cut within the deadline (reason=%s selected_splats=%s parents=%s)" % [
				lod_off_stats.get("hlod_reason", "MISSING"), lod_off_stats.get("hlod_selected_splats", "MISSING"), lod_off_stats.get("hlod_selected_parents", "MISSING")]):
			return false
		lod_off_stats = renderer.get_render_stats()
		if str(lod_off_stats.get("hlod_reason", "")) == "active" and int(lod_off_stats.get("hlod_selected_parents", -1)) == 0 and int(lod_off_stats.get("hlod_selected_splats", -1)) == n * n:
			break
	summary["lod_off_selected_splats"] = int(lod_off_stats.get("hlod_selected_splats", -1))
	summary["lod_off_selected_nodes"] = int(lod_off_stats.get("hlod_selected_nodes", -1))
	summary["lod_off_selected_parents"] = int(lod_off_stats.get("hlod_selected_parents", -1))
	summary["lod_off_lod_on_selected_nodes"] = summary["hlod_selected_nodes"]
	_scene = null
	scene.queue_free()
	await RenderingServer.frame_post_draw
	await RenderingServer.frame_post_draw
	return true


# A game edits the splats of the shown world: the left half turns red. A worker bakes the new tree and the world before the edit
# is drawn until then. In every frame the right half keeps its colour, and the left half is grey or red, never something else.
func _run_resident_edit_proof(world_node: GaussianSplatWorld3D, renderer: GaussianSplatRenderer, data: GaussianData, sh: PackedFloat32Array, n: int, summary: Dictionary) -> bool:
	var left := Vector2i(WI_SIZE.x / 2 - 30, WI_SIZE.y / 2)
	var right := Vector2i(WI_SIZE.x / 2 + 30, WI_SIZE.y / 2)
	var image := get_root().get_texture().get_image()
	var grey := _wi_classify(image.get_pixelv(left))
	if not _check(grey == "other" and _wi_classify(image.get_pixelv(right)) == grey, "edit: the slab is not grey on both sides before the edit"):
		return false
	var before := renderer.get_render_stats()
	var red := _wi_dc(Color(1.0, 0.0, 0.0))
	var edited := sh.duplicate()
	for iz in range(n):
		for ix in range(n / 2):
			for channel in range(3):
				edited[(iz * n + ix) * 3 + channel] = red[channel]
	data.set_spherical_harmonics(edited)
	var deadline := Time.get_ticks_msec() + AT_TIMEOUT_MSEC
	var red_frames := 0
	var grey_frames := 0
	var empty_frames := 0
	var st := {}
	while red_frames < AT_FRAMES:
		await GsRuntimeReport.frame_drawn()
		st = renderer.get_render_stats()
		if not _check(Time.get_ticks_msec() < deadline, "edit: the edited world was not drawn in time (red=%d grey=%d empty=%d outdated=%s reason=%s)" % [
				red_frames, grey_frames, empty_frames, st.get("hlod_outdated_worlds", "MISSING"), st.get("hlod_reason", "MISSING")]):
			return false
		image = get_root().get_texture().get_image()
		var l := _wi_classify(image.get_pixelv(left))
		var r := _wi_classify(image.get_pixelv(right))
		if l == "background" and r == "background":
			empty_frames += 1
			continue
		if not _check(r == grey and (l == grey or l == "wall"), "edit: a frame with neither the old nor the new world (left %s, right %s)" % [l, r]):
			return false
		if not _check(red_frames == 0 or l == "wall", "edit: the world before the edit came back"):
			return false
		red_frames += 1 if l == "wall" else 0
		grey_frames += 1 if l == grey else 0
	summary["edit_grey_frames"] = grey_frames
	summary["edit_empty_frames"] = empty_frames
	summary["edit_outdated_usec"] = int(st.get("hlod_last_outdated_usec", -1))
	for key in ["hlod_auto_tree_builds_total", "hlod_auto_tree_background_builds_total"]:
		if not _check(int(st.get(key, -1)) == int(before.get(key, -2)) + 1, "edit: %s did not count one bake on a worker (%s -> %s)" % [key, before.get(key, "MISSING"), st.get(key, "MISSING")]):
			return false
	if not _check(int(st.get("hlod_outdated_worlds", -1)) == 0 and int(st.get("hlod_outdated_worlds_total", -1)) == int(before.get("hlod_outdated_worlds_total", -2)) + 1,
			"edit: the time without the edit was not reported (%s worlds, %s in total)" % [st.get("hlod_outdated_worlds", "MISSING"), st.get("hlod_outdated_worlds_total", "MISSING")]):
		return false
	if not _check(empty_frames == 0, "edit: %d frames without a world" % empty_frames):
		return false
	# A transform that nothing can place, until the world is gone, and back: the edit is still there.
	deadline = Time.get_ticks_msec() + AT_TIMEOUT_MSEC
	world_node.scale = Vector3(1, 2, 1)
	var gone := false
	while not gone:
		await GsRuntimeReport.frame_drawn()
		if not _check(Time.get_ticks_msec() < deadline, "edit: the stretched world is still drawn"):
			return false
		image = get_root().get_texture().get_image()
		gone = _wi_classify(image.get_pixelv(left)) == "background" and _wi_classify(image.get_pixelv(right)) == "background"
	world_node.scale = Vector3.ONE
	red_frames = 0
	while red_frames < AT_FRAMES:
		await GsRuntimeReport.frame_drawn()
		if not _check(Time.get_ticks_msec() < deadline, "edit: the world did not come back after it was stretched"):
			return false
		image = get_root().get_texture().get_image()
		var l := _wi_classify(image.get_pixelv(left))
		var r := _wi_classify(image.get_pixelv(right))
		if red_frames == 0 and l == "background" and r == "background":
			continue
		if not _check(l == "wall" and r == grey, "edit: lost after the world was stretched (left %s, right %s)" % [l, r]):
			return false
		red_frames += 1
	return true


# PR-11a-1: path (c) is gone. A whole-tree (resident) HLOD world whose view the route refuses used to draw the canonical
# whole tree there (GPU-culled); it now draws no world splat, exactly as a streamed world, and the refusal is loud (its key
# in hlod_reason / hlod_last_refusal_reason, counted per key in hlod_refused_views_by_reason). A red whole-tree wall and a
# green node ball in front of it. Phases, each with its own wall-clock bound that binds the pass, RF_FRAMES consecutive
# frames each:
#   active  - the route draws both: world and object records, the wall probe red, the ball probe the object's colour.
#   ledger  - the route's limit forced below its own bytes (TESTS_ENABLED test_set_hlod_route_limit_override, which is G
#             since PR-11a-3c4): the route's own bytes are over G, so the publication neither holds nor brakes before the
#             attempt (C-B3): it re-prices the bundle against G (hlod_frame_over_budget_repriced_frames, counted in
#             hlod_frame_over_budget_frames). Nothing fits G = 1, so the attempt brakes under its own cause (not
#             frame_over_budget, never a hold; before c4 the view refusal route_memory_limit came later, in
#             prepare_hlod_frame), and the objects do not fit either, so the brake is empty: nothing of the route is drawn
#             or bound (never a canonical copy), no world record, both probes background. An empty brake skips the renderer
#             frame, so this phase counts engine frames.
#             With path (c) the wall drew here.
#   objects - a refusal AFTER the objects were admitted (TESTS_ENABLED test_set_hlod_hold_world_idle, the state of every
#             later refusal of the frame): only the objects draw, the wall probe background, the ball probe the object.
#   recovered - both forcings cleared: active again, the wall drawn.
const RF_TIMEOUT_MSEC := 60_000
const RF_FRAMES := 3
const RF_WALL_PROBE := Vector2i(48, 128) # world x of about -3 m on the wall at z = -10: the wall, never the ball.
const RF_BALL_PROBE := Vector2i(128, 128) # the ball's centre.


func _rf_sample(renderer: GaussianSplatRenderer, what: String) -> Dictionary:
	var st := renderer.get_render_stats()
	for key in ["frame_count", "hlod_active", "hlod_reason", "hlod_last_refusal_reason", "hlod_refused_views_by_reason",
			"hlod_world_draw_records", "hlod_instance_draw_records", "hlod_bound_relative", "hlod_streaming", "hlod_bound_atlas_valid",
			"hlod_emergency_brake_reason", "hlod_emergency_brake_action", "hlod_frame_over_budget_frames",
			"hlod_frame_over_budget_repriced_frames", "hlod_frame_over_budget_held_frames"]:
		if not _check(st.has(key), "%s: missing renderer field %s" % [what, key]):
			return {}
	var image := get_root().get_texture().get_image()
	if not _check(image != null and not image.is_empty(), "%s: post-draw capture missing" % what):
		return {}
	return {"frame_count": int(st["frame_count"]), "hlod_active": bool(st["hlod_active"]), "hlod_reason": str(st["hlod_reason"]),
			"last_refusal": str(st["hlod_last_refusal_reason"]), "by_reason": (st["hlod_refused_views_by_reason"] as Dictionary).duplicate(),
			"world_records": int(st["hlod_world_draw_records"]), "instance_records": int(st["hlod_instance_draw_records"]),
			"bound_relative": bool(st["hlod_bound_relative"]), "streaming": bool(st["hlod_streaming"]),
			"bound_atlas_valid": bool(st["hlod_bound_atlas_valid"]), "brake_reason": str(st["hlod_emergency_brake_reason"]),
			"brake_action": str(st["hlod_emergency_brake_action"]), "over_budget_frames": int(st["hlod_frame_over_budget_frames"]),
			"repriced_frames": int(st["hlod_frame_over_budget_repriced_frames"]), "held_frames": int(st["hlod_frame_over_budget_held_frames"]),
			"engine_frame": Engine.get_frames_drawn(), "wall": _wi_classify(image.get_pixelv(RF_WALL_PROBE)), "ball": _wi_classify(image.get_pixelv(RF_BALL_PROBE))}


# Pumps frames until RF_FRAMES consecutive fresh samples satisfy p_ok (returns "" when they do, else why not). The deadline
# binds the pass: a frame that ended past it fails. {} on failure, else the last sample.
func _rf_phase(renderer: GaussianSplatRenderer, what: String, p_ok: Callable, p_engine_frames := false) -> Dictionary:
	var deadline := Time.get_ticks_msec() + RF_TIMEOUT_MSEC
	var stable := 0
	var last := {}
	var why := "no frame"
	while stable < RF_FRAMES:
		await RenderingServer.frame_post_draw
		if not _check(Time.get_ticks_msec() < deadline, "%s: not %d consecutive frames within the deadline (%d so far): %s; last %s" % [what, RF_FRAMES, stable, why, str(last)]):
			return {}
		var sample := _rf_sample(renderer, what)
		if sample.is_empty():
			return {}
		# A fresh sample is a new drawn frame; in a phase whose frames are skipped (an empty brake), a new engine frame.
		var fresh_key := "engine_frame" if p_engine_frames else "frame_count"
		if not last.is_empty() and int(sample[fresh_key]) <= int(last[fresh_key]):
			continue
		why = p_ok.call(sample)
		stable = stable + 1 if why.is_empty() else 0
		last = sample
	return last


func _rf_active(sample: Dictionary) -> String:
	if not (sample["hlod_active"] and sample["hlod_reason"] == "active"):
		return "route not active"
	if sample["streaming"]:
		return "the fixture streams; it must be a whole-tree world"
	if sample["world_records"] <= 0 or sample["instance_records"] <= 0:
		return "world or object records missing"
	if sample["wall"] != "wall" or sample["ball"] != "instance":
		return "probes wall=%s ball=%s" % [sample["wall"], sample["ball"]]
	return ""


func _rf_ledger(sample: Dictionary, counted_before: int, repriced_before: int, held_before: int) -> String:
	# Not held and not braked before the attempt (C-B3): the re-priced attempt brakes under its own, named cause.
	if sample["hlod_active"] or not str(sample["brake_reason"]).begins_with("hlod_emergency_brake:") or sample["brake_reason"] == "hlod_emergency_brake:frame_over_budget":
		return "not braked by the re-priced attempt's own cause (reason %s, brake %s)" % [sample["hlod_reason"], sample["brake_reason"]]
	if not str(sample["hlod_reason"]).begins_with("hlod_") or sample["hlod_reason"] == "hlod_frame_over_budget":
		return "the brake's cause is not named (reason %s)" % sample["hlod_reason"]
	if int(sample["repriced_frames"]) <= repriced_before or int(sample["held_frames"]) != held_before:
		return "the route over G itself was not re-priced, or was held (re-priced %d -> %d, held %d -> %d)" % [repriced_before, sample["repriced_frames"], held_before, sample["held_frames"]]
	if sample["brake_action"] != "empty":
		return "the brake was not empty (action %s): a route over G was held or objects that do not fit G drew" % sample["brake_action"]
	if sample["world_records"] != 0 or sample["instance_records"] != 0:
		return "route records drawn"
	if sample["bound_relative"] or sample["bound_atlas_valid"]:
		return "an empty brake still binds a contract (relative %s, atlas %s)" % [sample["bound_relative"], sample["bound_atlas_valid"]]
	if int(sample["over_budget_frames"]) <= counted_before:
		return "the brake is not counted in hlod_frame_over_budget_frames"
	if sample["wall"] != "background" or sample["ball"] != "background":
		return "drawn although refused: wall=%s ball=%s" % [sample["wall"], sample["ball"]]
	return ""


func _rf_objects_only(sample: Dictionary) -> String:
	if sample["hlod_active"] or sample["hlod_reason"] != "hlod_test_world_held_idle":
		return "not refused after the objects (reason %s)" % sample["hlod_reason"]
	if sample["world_records"] != 0 or sample["instance_records"] <= 0:
		return "records world=%d objects=%d" % [sample["world_records"], sample["instance_records"]]
	if not sample["bound_relative"]:
		return "a non-relative (canonical) contract is bound"
	if sample["wall"] != "background" or sample["ball"] != "instance":
		return "probes wall=%s ball=%s (only the object may draw)" % [sample["wall"], sample["ball"]]
	return ""


func _run_resident_refusal_proof() -> bool:
	var previous_size := get_root().size
	get_root().size = WI_SIZE
	var world := _wi_wall(false)
	if not _check(world != null and world.has_hlod_tree() and world.has_resident_gaussian_data(), "refusal: whole-tree wall bake failed"):
		return false
	var scene := Node3D.new()
	get_root().add_child(scene)
	_scene = scene
	var camera := Camera3D.new()
	camera.fov = 60.0
	camera.near = 0.1
	camera.far = 100.0
	scene.add_child(camera)
	camera.make_current()
	var world_node := GaussianSplatWorld3D.new()
	world_node.set_auto_apply_on_ready(false)
	world_node.world = world
	scene.add_child(world_node)
	var ball := GaussianSplatNode3D.new()
	ball.set_splat_asset(_wi_ball(Color(0, 1, 0), 1101))
	ball.position = Vector3(0.0, 0.0, WI_FRONT_Z)
	scene.add_child(ball)
	world_node.apply_world()
	var summary := {}
	_metrics["resident_refusal"] = summary
	var renderer: GaussianSplatRenderer = null
	var wait_deadline := Time.get_ticks_msec() + RF_TIMEOUT_MSEC
	while renderer == null:
		await RenderingServer.frame_post_draw
		if not _check(Time.get_ticks_msec() < wait_deadline, "refusal: the world node has no renderer within the deadline"):
			return false
		renderer = world_node.get_renderer()
	for method in ["test_set_hlod_route_limit_override", "test_set_hlod_hold_world_idle"]:
		if not _check(renderer.has_method(method), "refusal: %s is unavailable (TESTS_ENABLED build required)" % method):
			return false
	var active := await _rf_phase(renderer, "refusal: active", _rf_active)
	if active.is_empty():
		return false
	summary["active"] = active
	# Ledger: refused before the objects are admitted. No world record, nothing drawn, counted under its key.
	var ledger_before := int(active["over_budget_frames"])
	renderer.test_set_hlod_route_limit_override(1)
	var ledger := await _rf_phase(renderer, "refusal: ledger", _rf_ledger.bind(ledger_before, int(active["repriced_frames"]), int(active["held_frames"])), true)
	renderer.test_set_hlod_route_limit_override(0) # Cleared on every path before the verdict.
	if ledger.is_empty():
		return false
	summary["ledger"] = ledger
	# Objects: refused after the objects were admitted. Only the objects draw.
	renderer.test_set_hlod_hold_world_idle(true)
	var objects := await _rf_phase(renderer, "refusal: objects only", _rf_objects_only)
	renderer.test_set_hlod_hold_world_idle(false)
	if objects.is_empty():
		return false
	summary["objects"] = objects
	var recovered := await _rf_phase(renderer, "refusal: recovered", _rf_active)
	if recovered.is_empty():
		return false
	summary["recovered"] = recovered
	_scene = null
	scene.queue_free()
	await RenderingServer.frame_post_draw
	await RenderingServer.frame_post_draw
	get_root().size = previous_size
	return true


# #1545, commit before latch. A frame latches its shadow rows before the colour publication runs. A contract rebuild that
# is already pending then (here a renderer grading change: rows_grading_or_sorter, which the rows themselves do not show)
# used to be latched over: the publication refused the whole route (hlod_shadow_rows_contract_changed_within_frame),
# and every later frame latched the same stale contract again, so the route never recovered. The gate: after the change
# no frame refuses the route, the shadow rows refused the latch at least once (the change was pending at the latch), the
# bundle is rebuilt and the route draws and casts again. The forcing control (GODOTGS_TEST_SHADOW_LATCH_BEFORE_COMMIT=1,
# the pre-fix order) must then never take the change over, while the accepted bundle draws and casts on.
const SL_TIMEOUT_MSEC := 90_000
const SL_REFUSAL := "hlod_shadow_rows_contract_changed_within_frame"
const SL_ENV := "GODOTGS_TEST_SHADOW_LATCH_BEFORE_COMMIT"
const SL_STAT_KEYS := ["hlod_bundle_builds", "hlod_shadow_rows_commit_pending_refusals", "hlod_shadow_rows_contract_refusals",
		"hlod_shadow_rows_contract_refusal_site"]


func _sl_stats(renderer: GaussianSplatRenderer, what: String) -> Dictionary:
	var st := _sc_stats(renderer, what)
	if st.is_empty():
		return {}
	for key in SL_STAT_KEYS:
		if not _check(st.has(key), "%s: missing renderer field %s" % [what, key]):
			return {}
	return st


func _sl_casting(st: Dictionary) -> bool:
	return str(st["hlod_reason"]) == "active" and int(st["hlod_world_draw_records"]) > 0 and int(st["hlod_instance_draw_records"]) > 0 \
			and int(st["shadow_caster_frame"]) == int(st["frame_count"]) - 1 and int(st["shadow_caster_passes_cast"]) > 0


# Pumps (wall clock bound) until 10 consecutive frames draw and cast on a bundle built after `builds`. Returns the last
# stats, with "refused_frames" counting the frames that refused the route; {} on a failed check or the deadline.
func _sl_recover(renderer: GaussianSplatRenderer, builds: int, deadline: int, what: String) -> Dictionary:
	var stable := 0
	var refused := 0
	var st := {}
	while stable < 10:
		await RenderingServer.frame_post_draw
		if not _check(Time.get_ticks_msec() < deadline, "%s: deadline (reason %s, refused frames %d)" % [what, st.get("hlod_reason", "MISSING"), refused]):
			return {}
		st = _sl_stats(renderer, what)
		if st.is_empty():
			return {}
		if str(st["hlod_reason"]) == SL_REFUSAL:
			refused += 1
		stable = stable + 1 if _sl_casting(st) and int(st["hlod_bundle_builds"]) > builds else 0
	st["refused_frames"] = refused
	return st


func _run_shadow_latch_commit_proof() -> bool:
	OS.unset_environment(SL_ENV)
	var proved := await _run_shadow_latch_commit_proof_body()
	OS.unset_environment(SL_ENV) # Restored on every path, before any verdict is read.
	return proved


func _run_shadow_latch_commit_proof_body() -> bool:
	var deadline := Time.get_ticks_msec() + SL_TIMEOUT_MSEC
	var world := _sc_slab(false)
	if not _check(world != null, "shadow latch: slab world bake failed"):
		return false
	var scene := Node3D.new()
	get_root().add_child(scene)
	_scene = scene
	var camera := Camera3D.new()
	scene.add_child(camera)
	camera.look_at_from_position(Vector3(0.0, 10.0, 10.0), Vector3.ZERO, Vector3.UP)
	camera.make_current()
	var light := DirectionalLight3D.new()
	light.shadow_enabled = true
	light.directional_shadow_max_distance = 40.0
	scene.add_child(light)
	light.look_at_from_position(Vector3(0.0, 10.0, 0.0), Vector3(0.0, 10.0, 0.0) + SC_LIGHT_DIR.normalized(), Vector3.FORWARD)
	var world_node := GaussianSplatWorld3D.new()
	world_node.set_auto_apply_on_ready(false)
	world_node.world = world
	world_node.set_hlod_tau_px(0.5)
	world_node.set_cast_shadow(true)
	scene.add_child(world_node)
	world_node.apply_world()
	var ball := GaussianSplatNode3D.new()
	ball.set_splat_asset(_wi_ball(Color(0.2, 0.8, 0.2), 7))
	ball.set_cast_shadow(true)
	ball.position = SC_BALL_CENTER
	scene.add_child(ball)
	var renderer: GaussianSplatRenderer = null
	var stable := 0
	var st := {}
	while stable < 10:
		await RenderingServer.frame_post_draw
		if not _check(Time.get_ticks_msec() < deadline, "shadow latch: never drew and cast (reason %s)" % st.get("hlod_reason", "MISSING")):
			return false
		renderer = world_node.get_renderer()
		if renderer == null:
			continue
		st = _sl_stats(renderer, "shadow latch warm-up")
		if st.is_empty():
			return false
		stable = stable + 1 if _sl_casting(st) else 0
	var summary := {}
	_metrics["shadow_latch_commit"] = summary
	# Gate: the grading change rebuilds the contract; the route is never refused for it.
	var before := st
	renderer.test_set_hlod_grading(ClassDB.instantiate("ColorGradingResource"))
	var after := await _sl_recover(renderer, int(before["hlod_bundle_builds"]), deadline, "shadow latch gate")
	if after.is_empty():
		return false
	summary["gate"] = {"refused_frames": after["refused_frames"], "builds": [before["hlod_bundle_builds"], after["hlod_bundle_builds"]],
			"commit_pending_refusals": [before["hlod_shadow_rows_commit_pending_refusals"], after["hlod_shadow_rows_commit_pending_refusals"]],
			"contract_refusals": [before["hlod_shadow_rows_contract_refusals"], after["hlod_shadow_rows_contract_refusals"]]}
	if not _check(int(after["refused_frames"]) == 0 and int(after["hlod_shadow_rows_contract_refusals"]) == int(before["hlod_shadow_rows_contract_refusals"]),
			"shadow latch gate: a pending rebuild refused the route (%s)" % summary["gate"]):
		return false
	if not _check(int(after["hlod_shadow_rows_commit_pending_refusals"]) > int(before["hlod_shadow_rows_commit_pending_refusals"]),
			"shadow latch gate: the rows never refused a latch over the pending rebuild, so the trigger did not reach the latch (%s)" % summary["gate"]):
		return false
	# Forcing control: the pre-fix order on the same trigger latches over the pending rebuild in every frame. The accepted bundle
	# draws and casts on (it was a refused route before), but the change is never taken over: what the gate above waits for.
	OS.set_environment(SL_ENV, "1")
	var control_before := after
	renderer.test_set_hlod_grading(ClassDB.instantiate("ColorGradingResource"))
	var cst := {}
	var not_casting := 0
	for i in range(30):
		await RenderingServer.frame_post_draw
		if not _check(Time.get_ticks_msec() < deadline, "shadow latch control: deadline"):
			return false
		cst = _sl_stats(renderer, "shadow latch control")
		if cst.is_empty():
			return false
		not_casting += 0 if _sl_casting(cst) else 1
	summary["control"] = {"not_casting": not_casting, "builds": [control_before["hlod_bundle_builds"], cst["hlod_bundle_builds"]],
			"commit_pending_refusals": [control_before["hlod_shadow_rows_commit_pending_refusals"], cst["hlod_shadow_rows_commit_pending_refusals"]],
			"contract_refusals": [control_before["hlod_shadow_rows_contract_refusals"], cst["hlod_shadow_rows_contract_refusals"]]}
	if not _check(int(cst["hlod_bundle_builds"]) == int(control_before["hlod_bundle_builds"]) and int(cst["hlod_shadow_rows_commit_pending_refusals"]) == int(control_before["hlod_shadow_rows_commit_pending_refusals"]),
			"shadow latch control: the pre-fix order took the change over; the gate is not evidence (%s)" % summary["control"]):
		return false
	if not _check(not_casting == 0 and int(cst["hlod_shadow_rows_contract_refusals"]) == int(control_before["hlod_shadow_rows_contract_refusals"]),
			"shadow latch control: the accepted bundle did not draw and cast on while the change waited (%s)" % summary["control"]):
		return false
	# Back to the fixed order: the change that waited is taken over.
	OS.unset_environment(SL_ENV)
	var recovered := await _sl_recover(renderer, int(control_before["hlod_bundle_builds"]), deadline, "shadow latch recovery")
	if recovered.is_empty():
		return false
	summary["recovered_builds"] = recovered["hlod_bundle_builds"]
	_scene = null
	scene.queue_free()
	await RenderingServer.frame_post_draw
	await RenderingServer.frame_post_draw
	return true


# Light-view world cut (one-route PR-5b, #1599; renderer/hlod_light_view_cut.h). Every directional cascade of a world casts
# the world from its own HLOD cut, committed at the frame boundary from this frame's cascades, never from the main view's
# records. One streamed (paged) world: a slab in view and an occluder bar behind the camera, toward the light, whose
# shadow falls on the floor the camera sees. Every judged frame is checked; readiness waits are wall-clock bound.
#   gate 1 (world shadow from the light's view): the occluder's floor ROI is darker than the control (cast_shadow off) by
#     SC_MAX_RATIO or more, the reference ROI unchanged; this frame's directional passes cast world records from their own
#     cuts (shadow_caster_world_cut_splats > 0, none refused, no coverage miss, shadow_casters_rastered > 0).
#     Control main_cut (GODOTGS_TEST_LIGHT_VIEW_MAIN_VIEW_CUT=1, the list before PR-5b): the predicate holds on no
#     judged frame; the occluder's shadow is gone.
#   gate 2 (fast camera at a cascade edge): four splits, split 1 set so the occluder's floor shadow lies just past cascade
#     0's far edge; the camera moves LW_STEP metres per frame. Every frame: the shadow is there and no coverage miss.
#     Control previous_frusta (GODOTGS_TEST_LIGHT_VIEW_PREVIOUS_FRUSTA=1: the cut selected for frame N-1's cascades, no
#     margin): coverage misses on the moving frames, and those faces cast nothing.
#     Control shifted (GODOTGS_TEST_LIGHT_VIEW_SHIFT_PRESELECTION=<m>): misses are counted; with the check off
#     (GODOTGS_TEST_LIGHT_VIEW_COVERAGE_CHECK_OFF=1) the same shift goes unnoticed (0 misses): the check is what sees it.
#   gate 3 (eviction protection under pressure): the same scene with a tight atlas budget and a camera sweep. Precondition
#     hlod_stream_evicted_total grows (else the gate is NOT RUN and fails). No node an owner draws or holds is evicted
#     (hlod_stream_evicted_owner_drawn_total does not grow), no drawn node is non-resident (main view and light views),
#     and the route is active again with ready light views after the sweep (no LOADING livelock). The owners'
#     starvation counters are reported. Control legacy (GODOTGS_TEST_HLOD_LEGACY_SHARED_OWNERS=1) is run by hand.
const LW_TIMEOUT_MSEC := 180_000
const LW_FRAMES := 16
const LW_SETTLE_FRAMES := 4
const LW_LIGHT_DIR := Vector3(0.0, -1.0, -2.0)
const LW_CAMERA := Vector3(0.0, 3.0, 5.0)
const LW_CAMERA_TARGET := Vector3(0.0, 0.0, -3.0)
const LW_OCCLUDER_Y := 3.5
const LW_OCCLUDER_Z := 9.0 # Behind the camera (it looks toward -Z from z = 5).
const LW_VISIBLE_CENTER := Vector3(2.5, 1.0, -3.0)
const LW_REFERENCE := Vector3(-2.5, 0.0, -1.0)
const LW_STEP := 1.5 # Metres per frame along x in gate 2.
const LW_PATH := 8 # Frames per sweep in gate 2 and 3.
const LW_MIN_SWEEPS := 6 # Gate 3's minimum path coverage, kept apart from its eviction precondition.
const LW_MAIN_CUT_ENV := "GODOTGS_TEST_LIGHT_VIEW_MAIN_VIEW_CUT"
const LW_PREVIOUS_ENV := "GODOTGS_TEST_LIGHT_VIEW_PREVIOUS_FRUSTA"
const LW_SHIFT_ENV := "GODOTGS_TEST_LIGHT_VIEW_SHIFT_PRESELECTION"
const LW_CHECK_OFF_ENV := "GODOTGS_TEST_LIGHT_VIEW_COVERAGE_CHECK_OFF"
const LW_ATLAS_SETTING := "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb"
const LW_ATLAS_MB := 24 # Gate 3: the streamed atlas (about 130k records) holds a fraction of the 480k-splat world.
const LW_STAT_KEYS := ["frame_count", "hlod_reason", "hlod_world_draw_records", "shadow_caster_frame", "shadow_casters_rastered",
		"shadow_caster_world_cut_passes", "shadow_caster_world_cut_records", "shadow_caster_world_cut_splats",
		"shadow_caster_world_cut_refused", "shadow_caster_world_cut_last_refusal", "hlod_light_view_coverage_miss",
		"hlod_light_view_coverage_miss_total", "hlod_light_views", "hlod_light_views_ready", "hlod_light_views_loading",
		"hlod_light_views_refused", "hlod_light_view_last_refusal", "hlod_light_view_records", "hlod_light_view_nonresident_drawn",
		"hlod_light_view_cascade_selected_splats", "hlod_stream_nonresident_drawn", "shadow_caster_last_refusal"]


# A slab of n x m splats, centred at `center`, horizontal, size sx x sz metres.
func _lw_slab(data_pos: PackedVector3Array, center: Vector3, n: int, m: int, sx: float, sz: float) -> void:
	for iz in range(m):
		for ix in range(n):
			data_pos.append(center + Vector3(-0.5 * sx + sx * (ix + 0.5) / n, 0.0, -0.5 * sz + sz * (iz + 0.5) / m))


func _lw_world(bar_length: float, extra_rows: int) -> GaussianSplatWorld:
	var pos := PackedVector3Array()
	# More splats than one tree node holds (gs_hlod::kMaxNodeSplats = 16384), so the tree separates the slab in view from
	# the occluder and the main view's cut can leave the occluder out (the main-cut control proves it does).
	_lw_slab(pos, LW_VISIBLE_CENTER, 128, 128, 1.6, 1.6)
	_lw_slab(pos, Vector3(0.0, LW_OCCLUDER_Y, LW_OCCLUDER_Z), int(bar_length * 48.0), 64, bar_length, 1.6)
	# Gate 3: more world ground far from the camera, so a tight atlas must evict while the camera sweeps.
	for r in range(extra_rows):
		_lw_slab(pos, Vector3(-30.0 + 12.0 * (r % 6), 0.02, -10.0 - 8.0 * (r / 6)), 128, 128, 4.0, 4.0)
	var data := GaussianData.new()
	data.resize(pos.size())
	var sc := PackedVector3Array()
	var rot: Array[Quaternion] = []
	var op := PackedFloat32Array()
	var sh := PackedFloat32Array()
	var grey := _wi_dc(Color(0.6, 0.6, 0.6))
	for i in range(pos.size()):
		sc.append(Vector3(0.03, 0.01, 0.03))
		rot.append(Quaternion())
		op.append(0.97)
		sh.append_array(grey)
	data.set_positions(pos)
	data.set_scales(sc)
	data.set_rotations(rot)
	data.set_opacities(op)
	data.set_spherical_harmonics(sh)
	var w := GaussianSplatWorld.new()
	w.gaussian_data = data
	if w.bake_hlod() != OK or not w.has_hlod_tree():
		return null
	var path := _world_path("hlod_light_view_world")
	if w.save_hlod_paged(path) != OK:
		return null
	var loaded: GaussianSplatWorld = ResourceLoader.load(path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE)
	return loaded if loaded != null and loaded.has_hlod_paged_source() else null


func _lw_floor_point(p: Vector3) -> Vector3:
	var d := LW_LIGHT_DIR.normalized()
	return p + d * (p.y / -d.y)


func _lw_sample(camera: Camera3D, renderer: GaussianSplatRenderer, occluder_x: float, what: String) -> Dictionary:
	var img := get_root().get_texture().get_image()
	if not _check(img != null and img.get_size() == WI_SIZE, "%s: viewport capture missing" % what):
		return {}
	var out := {}
	var points := {"occluder": _lw_floor_point(Vector3(occluder_x, LW_OCCLUDER_Y, LW_OCCLUDER_Z)), "reference": LW_REFERENCE + Vector3(camera.position.x, 0.0, 0.0)}
	for key in points:
		if not _check(camera.is_position_in_frustum(points[key]), "%s: the %s floor ROI is not in the camera's view" % [what, key]):
			return {}
		var lum := _sc_roi(img, camera.unproject_position(points[key]))
		if not _check(lum >= 0.0, "%s: %s ROI outside the target" % [what, key]):
			return {}
		out[key] = lum
	var st := renderer.get_render_stats()
	for key in LW_STAT_KEYS:
		if not _check(st.has(key), "%s: missing renderer field %s" % [what, key]):
			return {}
	out["stats"] = st
	return out


# The gate predicate on one frame ("" when it holds). Gate 2's camera may see no world at all (main_world false): its
# cascades still cast the occluder from their own cuts.
func _lw_predicate(sample: Dictionary, control: Dictionary, main_world := true) -> String:
	var st: Dictionary = sample["stats"]
	if str(st["hlod_reason"]) != "active" or (main_world and int(st["hlod_world_draw_records"]) <= 0):
		return "route %s, world records %s" % [st["hlod_reason"], st["hlod_world_draw_records"]]
	if int(st["shadow_caster_frame"]) != int(st["frame_count"]) - 1 or int(st["shadow_casters_rastered"]) <= 0:
		return "no fresh cast pass (shadow_caster_frame %s, frame_count %s, rastered %s, last refusal %s)" % [st["shadow_caster_frame"], st["frame_count"], st["shadow_casters_rastered"], st["shadow_caster_last_refusal"]]
	if int(st["shadow_caster_world_cut_passes"]) <= 0 or int(st["shadow_caster_world_cut_splats"]) <= 0:
		return "no world records from a light-view cut (passes %s, splats %s, views %s ready %s loading %s refused %s, last %s / %s)" % [st["shadow_caster_world_cut_passes"], st["shadow_caster_world_cut_splats"], st["hlod_light_views"], st["hlod_light_views_ready"], st["hlod_light_views_loading"], st["hlod_light_views_refused"], st["hlod_light_view_last_refusal"], st["shadow_caster_world_cut_last_refusal"]]
	if int(st["shadow_caster_world_cut_refused"]) != 0 or int(st["hlod_light_view_coverage_miss"]) != 0:
		return "world part refused on %s faces (%s), coverage misses %s" % [st["shadow_caster_world_cut_refused"], st["shadow_caster_world_cut_last_refusal"], st["hlod_light_view_coverage_miss"]]
	var occluder := float(sample["occluder"]) / float(control["occluder"])
	var reference := float(sample["reference"]) / float(control["reference"])
	if occluder > SC_MAX_RATIO:
		return "the world occluder behind the camera casts no shadow on the visible floor (ROI ratio %.3f > %.2f)" % [occluder, SC_MAX_RATIO]
	if abs(reference - 1.0) > 1.0 - SC_GONE_RATIO:
		return "the lit reference ROI changed (ratio %.3f): the darkening is not a local shadow" % reference
	return ""


func _lw_brief(sample: Dictionary, control: Dictionary) -> Dictionary:
	var st: Dictionary = sample["stats"]
	var out := {"occluder": float(sample["occluder"]) / float(control["occluder"]), "reference": float(sample["reference"]) / float(control["reference"])}
	for key in ["frame_count", "shadow_casters_rastered", "shadow_caster_world_cut_passes", "shadow_caster_world_cut_records",
			"shadow_caster_world_cut_splats", "shadow_caster_world_cut_refused", "shadow_caster_world_cut_last_refusal",
			"hlod_light_view_coverage_miss", "hlod_light_views", "hlod_light_views_ready", "hlod_light_view_records",
			"hlod_light_view_cascade_selected_splats", "hlod_world_draw_records", "shadow_caster_last_refusal"]:
		out[key] = st[key]
	return out


func _run_light_view_world_proof() -> bool:
	var saved := {}
	for key in [LW_MAIN_CUT_ENV, LW_PREVIOUS_ENV, LW_SHIFT_ENV, LW_CHECK_OFF_ENV]:
		saved[key] = OS.get_environment(key)
	var atlas_before = ProjectSettings.get_setting(LW_ATLAS_SETTING, 0)
	var ok: bool = await _run_light_view_world_proof_body()
	for key in saved:
		_lv_set_env(key, saved[key])
	ProjectSettings.set_setting(LW_ATLAS_SETTING, atlas_before)
	return ok


func _lw_build_scene(world: GaussianSplatWorld, four_splits: bool) -> Dictionary:
	var scene := Node3D.new()
	get_root().add_child(scene)
	_scene = scene
	var env := Environment.new()
	env.background_mode = Environment.BG_COLOR
	env.background_color = Color.BLACK
	env.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	env.ambient_light_color = Color.WHITE
	env.ambient_light_energy = 0.08
	var world_env := WorldEnvironment.new()
	world_env.environment = env
	scene.add_child(world_env)
	var camera := Camera3D.new()
	camera.fov = 60.0
	camera.near = 0.1
	camera.far = 60.0
	scene.add_child(camera)
	camera.look_at_from_position(LW_CAMERA, LW_CAMERA_TARGET, Vector3.UP)
	camera.make_current()
	var light := DirectionalLight3D.new()
	light.shadow_enabled = true
	light.light_energy = 0.5
	light.directional_shadow_max_distance = 30.0
	if four_splits:
		light.directional_shadow_mode = DirectionalLight3D.SHADOW_PARALLEL_4_SPLITS
		# Split 1 just before the occluder's floor shadow: its view depth from the camera, minus a quarter metre.
		var shadow_point := _lw_floor_point(Vector3(0.0, LW_OCCLUDER_Y, LW_OCCLUDER_Z))
		var forward := (LW_CAMERA_TARGET - LW_CAMERA).normalized()
		var depth := (shadow_point - LW_CAMERA).dot(forward)
		light.directional_shadow_split_1 = clamp((depth - 0.25 - camera.near) / (light.directional_shadow_max_distance - camera.near), 0.01, 0.5)
		light.directional_shadow_split_2 = 0.5
		light.directional_shadow_split_3 = 0.75
	else:
		light.directional_shadow_mode = DirectionalLight3D.SHADOW_ORTHOGONAL
	scene.add_child(light)
	light.look_at_from_position(Vector3(0.0, 12.0, 0.0), Vector3(0.0, 12.0, 0.0) + LW_LIGHT_DIR.normalized(), Vector3.UP)
	var floor_mesh := PlaneMesh.new()
	floor_mesh.size = Vector2(60.0, 60.0)
	var floor_material := StandardMaterial3D.new()
	floor_material.albedo_color = Color.WHITE
	floor_material.roughness = 1.0
	floor_mesh.material = floor_material
	var floor_node := MeshInstance3D.new()
	floor_node.mesh = floor_mesh
	floor_node.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	scene.add_child(floor_node)
	var world_node := GaussianSplatWorld3D.new()
	world_node.set_auto_apply_on_ready(false)
	world_node.world = world
	world_node.set_hlod_tau_px(0.5)
	world_node.set_cast_shadow(false)
	scene.add_child(world_node)
	world_node.apply_world()
	return {"scene": scene, "camera": camera, "light": light, "world_node": world_node}


func _lw_wait_active(world_node: GaussianSplatWorld3D, deadline: int, what: String) -> GaussianSplatRenderer:
	var renderer: GaussianSplatRenderer = null
	var stable := 0
	var last := {}
	while Time.get_ticks_msec() < deadline and stable < 10:
		await RenderingServer.frame_post_draw
		renderer = world_node.get_renderer()
		if renderer == null:
			continue
		last = renderer.get_render_stats()
		stable = stable + 1 if str(last.get("hlod_reason", "")) == "active" and int(last.get("hlod_world_draw_records", 0)) > 0 else 0
	if not _check(stable >= 10, "%s: the streamed world never became active (reason=%s)" % [what, last.get("hlod_reason", "MISSING")]):
		return null
	return renderer


# Control samples along a camera path (cast_shadow off), one per path frame.
func _lw_path_x(f: int) -> float:
	var k := f % (2 * LW_PATH)
	var i := k if k < LW_PATH else 2 * LW_PATH - k
	return -0.5 * LW_STEP * LW_PATH + LW_STEP * i


func _run_light_view_world_proof_body() -> bool:
	var deadline := Time.get_ticks_msec() + LW_TIMEOUT_MSEC
	var summary := {}
	_metrics["light_view_world"] = summary
	get_root().size = WI_SIZE # The ROIs are judged on a WI_SIZE capture, whatever ran before.
	var world := _lw_world(4.0, 0)
	if not _check(world != null, "light-view world: world bake/paged load failed"):
		return false
	var built := _lw_build_scene(world, false)
	var camera: Camera3D = built["camera"]
	var world_node: GaussianSplatWorld3D = built["world_node"]
	if not _check(not camera.is_position_in_frustum(Vector3(0.0, LW_OCCLUDER_Y, LW_OCCLUDER_Z)) and camera.is_position_in_frustum(LW_VISIBLE_CENTER), "light-view world: the scene does not put the occluder behind the camera and the slab in view"):
		return false
	var renderer := await _lw_wait_active(world_node, deadline, "light-view world")
	if renderer == null:
		return false
	# Control: the world casts nothing.
	var control_samples: Array = []
	for f in range(LW_FRAMES):
		if not await _no_frame(deadline, "light-view world, control"):
			return false
		var s := _lw_sample(camera, renderer, 0.0, "light-view world, control frame %d" % f)
		if s.is_empty():
			return false
		control_samples.append(s)
	var control := {"occluder": _sc_mean(control_samples, "occluder"), "reference": _sc_mean(control_samples, "reference")}
	summary["control"] = control
	if not _check(control["occluder"] > 0.1 and control["reference"] > 0.1 and control["reference"] < 0.95, "light-view world: the control floor is unlit or saturated (%s)" % control):
		return false
	world_node.set_cast_shadow(true)
	# Gate 1. Wait (wall clock) for the first frame that holds, then every judged frame must hold.
	var why := "no frame"
	var sample := {}
	while Time.get_ticks_msec() < deadline:
		if not await _no_frame(deadline, "light-view world, cast"):
			return false
		sample = _lw_sample(camera, renderer, 0.0, "light-view world, cast")
		if sample.is_empty():
			return false
		why = _lw_predicate(sample, control)
		summary["cast_wait_last"] = why
		if why.is_empty():
			break
	if not _check(why.is_empty(), "light-view world (gate 1): the world occluder behind the camera never shadowed the visible floor: %s" % why):
		return false
	for f in range(LW_FRAMES):
		if not await _no_frame(deadline, "light-view world, cast"):
			return false
		sample = _lw_sample(camera, renderer, 0.0, "light-view world, cast frame %d" % f)
		if sample.is_empty():
			return false
		why = _lw_predicate(sample, control)
		if not _check(why.is_empty(), "light-view world (gate 1) frame %d: %s" % [f, why]):
			return false
	summary["gate1"] = _lw_brief(sample, control)
	if not _sc_save(get_root().get_texture().get_image(), "light_view_world_cast", summary):
		return false
	# Control main_cut: the directional passes take the main view's world records (before PR-5b).
	_lv_set_env(LW_MAIN_CUT_ENV, "1")
	var held := 0
	var judged := 0
	for f in range(LW_FRAMES + LW_SETTLE_FRAMES):
		if not await _no_frame(deadline, "light-view world, main cut"):
			return false
		sample = _lw_sample(camera, renderer, 0.0, "light-view world, main cut frame %d" % f)
		if sample.is_empty():
			return false
		if f < LW_SETTLE_FRAMES:
			continue
		judged += 1
		held += 1 if _lw_predicate(sample, control).is_empty() else 0
		if not _check(float(sample["occluder"]) / float(control["occluder"]) >= SC_GONE_RATIO, "light-view world, main cut frame %d: the occluder still shadows the floor (%s)" % [f, _lw_brief(sample, control)]):
			return false
	_lv_set_env(LW_MAIN_CUT_ENV, "")
	summary["main_cut"] = {"judged": judged, "predicate_held": held, "last": _lw_brief(sample, control)}
	if not _check(judged == LW_FRAMES and held == 0, "light-view world: the main-view-cut control held the gate predicate on %d of %d frames" % [held, judged]):
		return false
	await _no_free(built["scene"])
	if not await _run_light_view_cascade_edge_proof(deadline, summary):
		return false
	return await _run_light_view_eviction_proof(deadline, summary)


# Gate 2: four splits, the occluder's floor shadow just past cascade 0's far edge, the camera moving LW_STEP m per frame.
func _lw_run_path(camera: Camera3D, renderer: GaussianSplatRenderer, frames: int, deadline: int, what: String, scale := 1.0) -> Array:
	var out: Array = []
	for f in range(frames):
		var x := _lw_path_x(f) * scale
		camera.look_at_from_position(LW_CAMERA + Vector3(x, 0.0, 0.0), LW_CAMERA_TARGET + Vector3(x, 0.0, 0.0), Vector3.UP)
		if not await _no_frame(deadline, what):
			return []
		var s := _lw_sample(camera, renderer, x, "%s frame %d" % [what, f])
		if s.is_empty():
			return []
		s["x"] = x
		out.append(s)
	return out


func _run_light_view_cascade_edge_proof(deadline: int, summary: Dictionary) -> bool:
	var world := _lw_world(24.0, 0) # A bar long enough to shadow the floor under every camera position of the path.
	if not _check(world != null, "light-view cascade edge: world bake/paged load failed"):
		return false
	var built := _lw_build_scene(world, true)
	var camera: Camera3D = built["camera"]
	var world_node: GaussianSplatWorld3D = built["world_node"]
	var renderer := await _lw_wait_active(world_node, deadline, "light-view cascade edge")
	if renderer == null:
		return false
	var path_frames := 2 * LW_PATH
	# Control along the path (nothing casts): per path position.
	var control_path := await _lw_run_path(camera, renderer, path_frames, deadline, "light-view cascade edge, control")
	if control_path.is_empty():
		return false
	world_node.set_cast_shadow(true)
	# Settle (wall clock): the light views ready at the first path position.
	var ready := false
	var settle_why := "no frame"
	while Time.get_ticks_msec() < deadline and not ready:
		var settle := await _lw_run_path(camera, renderer, 1, deadline, "light-view cascade edge, settle")
		if settle.is_empty():
			return false
		settle_why = _lw_predicate(settle[0], control_path[0], false)
		ready = settle_why.is_empty()
	if not _check(ready, "light-view cascade edge: the light views never became ready: %s" % settle_why):
		return false
	var gate_path := await _lw_run_path(camera, renderer, path_frames, deadline, "light-view cascade edge, cast")
	if gate_path.is_empty():
		return false
	for f in range(path_frames):
		var why := _lw_predicate(gate_path[f], control_path[f], false)
		if not _check(why.is_empty(), "light-view cascade edge (gate 2) frame %d at x=%.2f: %s" % [f, gate_path[f]["x"], why]):
			return false
	summary["gate2"] = {"frames": path_frames, "step_m": LW_STEP, "split_1": built["light"].directional_shadow_split_1,
			"last": _lw_brief(gate_path[-1], control_path[-1])}
	# Control previous_frusta: the cut is selected for frame N-1's cascades, no margin. Moving frames must miss.
	_lv_set_env(LW_PREVIOUS_ENV, "1")
	var lagged := await _lw_run_path(camera, renderer, path_frames, deadline, "light-view cascade edge, previous frusta")
	_lv_set_env(LW_PREVIOUS_ENV, "")
	if lagged.is_empty():
		return false
	var misses := 0
	var held := 0
	for f in range(1, path_frames):
		misses += int(lagged[f]["stats"]["hlod_light_view_coverage_miss"])
		held += 1 if _lw_predicate(lagged[f], control_path[f], false).is_empty() else 0
	summary["previous_frusta"] = {"coverage_misses": misses, "predicate_held": held, "frames": path_frames - 1}
	if not _check(misses > 0 and held < path_frames - 1, "light-view cascade edge: the frame-lagged control was not caught (misses %d, predicate held on %d of %d)" % [misses, held, path_frames - 1]):
		return false
	# Control shifted pre-computation: counted with the check, unnoticed without it.
	var texel := 0.0
	_lv_set_env(LW_SHIFT_ENV, "0.5")
	var shifted := await _lw_run_path(camera, renderer, LW_SETTLE_FRAMES, deadline, "light-view cascade edge, shifted")
	_lv_set_env(LW_CHECK_OFF_ENV, "1")
	var unchecked := await _lw_run_path(camera, renderer, LW_SETTLE_FRAMES, deadline, "light-view cascade edge, shifted, check off")
	_lv_set_env(LW_CHECK_OFF_ENV, "")
	_lv_set_env(LW_SHIFT_ENV, "")
	if shifted.is_empty() or unchecked.is_empty():
		return false
	var shifted_misses := 0
	var unchecked_misses := 0
	for f in range(1, LW_SETTLE_FRAMES):
		shifted_misses += int(shifted[f]["stats"]["hlod_light_view_coverage_miss"])
		unchecked_misses += int(unchecked[f]["stats"]["hlod_light_view_coverage_miss"])
	summary["shifted"] = {"misses_checked": shifted_misses, "misses_check_off": unchecked_misses}
	if not _check(shifted_misses > 0 and unchecked_misses == 0, "light-view cascade edge: the shifted pre-computation control (misses with the check %d, without %d)" % [shifted_misses, unchecked_misses]):
		return false
	await _no_free(built["scene"])
	return true


# Gate 3: a tight atlas and a camera sweep: evictions happen, and none of them takes a node an owner draws or holds.
func _run_light_view_eviction_proof(deadline: int, summary: Dictionary) -> bool:
	ProjectSettings.set_setting(LW_ATLAS_SETTING, LW_ATLAS_MB)
	var world := _lw_world(24.0, 24)
	if not _check(world != null, "light-view eviction: world bake/paged load failed"):
		return false
	var built := _lw_build_scene(world, true)
	var camera: Camera3D = built["camera"]
	var world_node: GaussianSplatWorld3D = built["world_node"]
	world_node.set_cast_shadow(true)
	var renderer := await _lw_wait_active(world_node, deadline, "light-view eviction")
	if renderer == null:
		return false
	var first := renderer.get_render_stats()
	for key in ["hlod_stream_evicted_total", "hlod_stream_evicted_owner_drawn_total", "hlod_stream_owners", "hlod_stream_owner_starved_passes_total", "hlod_stream_owner_starve_streak_max", "hlod_stream_nonresident_drawn", "hlod_light_view_nonresident_drawn"]:
		if not _check(first.has(key), "light-view eviction: missing renderer field %s" % key):
			return false
	var sweeps := 0
	var last := first
	var evictions := 0
	# At least LW_MIN_SWEEPS sweeps (the path coverage), and then on until an eviction has been observed or the deadline
	# passes (Codex P1 on #1602): the eviction precondition waits on the streamer, never on a fixed sweep count.
	while sweeps < LW_MIN_SWEEPS or evictions == 0:
		if not _check(Time.get_ticks_msec() < deadline, "light-view eviction (gate 3): NOT RUN, the deadline passed after %d sweeps with %d evictions" % [sweeps, evictions]):
			return false
		# A wide sweep (+-24 m): the world beyond the atlas comes into both the camera's and the cascades' demand.
		var frames := await _lw_run_path(camera, renderer, 2 * LW_PATH, deadline, "light-view eviction, sweep %d" % sweeps, 4.0)
		if frames.is_empty():
			return false
		last = frames[-1]["stats"]
		sweeps += 1
		evictions = int(last["hlod_stream_evicted_total"]) - int(first["hlod_stream_evicted_total"])
	var owner_drawn_evicted := int(last["hlod_stream_evicted_owner_drawn_total"] if last["hlod_stream_evicted_owner_drawn_total"] != null else -1) - int(first["hlod_stream_evicted_owner_drawn_total"] if first["hlod_stream_evicted_owner_drawn_total"] != null else 0)
	var report := {"atlas_records": last.get("hlod_stream_atlas_records", -1), "evictions": evictions, "evicted_owner_drawn": owner_drawn_evicted, "owners": last["hlod_stream_owners"],
			"owner_starved_passes_total": last["hlod_stream_owner_starved_passes_total"], "owner_starve_streak_max": last["hlod_stream_owner_starve_streak_max"],
			"nonresident_drawn": last["hlod_stream_nonresident_drawn"], "light_view_nonresident_drawn": last["hlod_light_view_nonresident_drawn"], "sweeps": sweeps,
			"atlas_mb": LW_ATLAS_MB, "legacy_owners_env": OS.get_environment("GODOTGS_TEST_HLOD_LEGACY_SHARED_OWNERS") == "1"}
	summary["gate3"] = report
	if not _check(evictions > 0, "light-view eviction (gate 3): NOT RUN, no eviction under the tight atlas (%s)" % report):
		return false
	if not _check(last["hlod_stream_owners"] != null and int(last["hlod_stream_owners"]) >= 2, "light-view eviction (gate 3): the light views are not owners of the residency (%s)" % report):
		return false
	if not _check(owner_drawn_evicted == 0 and int(last["hlod_stream_nonresident_drawn"]) == 0 and int(last["hlod_light_view_nonresident_drawn"]) == 0, "light-view eviction (gate 3): a node an owner draws or holds was evicted or drawn non-resident (%s)" % report):
		return false
	# No LOADING livelock: parked, the route is active with every light view ready again within the deadline.
	camera.look_at_from_position(LW_CAMERA, LW_CAMERA_TARGET, Vector3.UP)
	var settled := false
	var st := {}
	while not settled:
		# The clock is checked right after each frame (deadline-aware helper), before `settled` can be accepted (Codex P1).
		if not await _no_frame(deadline, "light-view eviction (gate 3), settle"):
			return false
		st = renderer.get_render_stats()
		settled = str(st["hlod_reason"]) == "active" and int(st["hlod_light_views"]) > 0 and int(st["hlod_light_views_ready"]) == int(st["hlod_light_views"])
	report["settled"] = settled
	report["settled_reason"] = st.get("hlod_reason", "MISSING")
	report["settled_light_views"] = "%s/%s" % [st.get("hlod_light_views_ready", -1), st.get("hlod_light_views", -1)]
	if not _check(settled, "light-view eviction (gate 3): LOADING livelock, the route or its light views never became ready again (%s)" % report):
		return false
	await _no_free(built["scene"])
	return true


# PR-11b (owner decision OD-4a): the screen-space painterly pass is not ported. Painterly is refused renderer-wide with
# one reason key, and the frame draws exactly what it draws without painterly: the world and the objects on the HLOD
# route, never an empty frame, never a paged world loaded into memory. Three scenes: a whole-tree
# world with an object, a V4 paged world, and an object without a world. Each runs painterly off, then on, at the same
# pose, and judges the on frames against the off frames.
# The paged scene has no object: an object node re-pushes its own painterly flag whenever it re-applies its renderer
# settings, forced off while the renderer also draws other content (#329 P2 gate), and beside a streamed world it
# re-applies continuously, so the renderer-wide flag never stays on there. That is node ownership of the renderer-wide
# flag, not the refusal; the whole-tree scene proves world and object together.
# Mutation: before PR-11b the whole-tree world left the route under painterly (unsupported_view_or_material), the paged
# world was loaded into memory (hlod_paged_painterly_enabled), and no source published the reason or the counter.
const PR_TIMEOUT_MSEC := 90_000
const PR_STABLE_FRAMES := 10
const PR_REFUSAL := "painterly_pending_per_splat_stylisation"
const PR_STAT_KEYS := ["frame_count", "hlod_reason", "hlod_world_draw_records", "hlod_instance_draw_records",
		"hlod_streaming", "painterly_enabled", "painterly_refusal_reason",
		"painterly_refused_frames", "stage_raster_painterly"]
# A pixel differs when a channel moves by more than 2/255. The painterly frames may differ from the off frames by at
# most this share of the frame: the setting has no effect, and the pass this replaces moved far more than this.
const PR_PIXEL_TOLERANCE := 2.0 / 255.0
const PR_MAX_DIFFER_RATIO := 0.01


func _pr_count(img: Image) -> Dictionary:
	var counts := {"wall": 0, "instance": 0, "background": 0, "other": 0}
	for y in range(img.get_height()):
		for x in range(img.get_width()):
			var kind := _wi_classify(img.get_pixel(x, y))
			counts[kind] = int(counts[kind]) + 1
	return counts


func _pr_differing(a: Image, b: Image) -> int:
	var n := 0
	for y in range(a.get_height()):
		for x in range(a.get_width()):
			var p := a.get_pixel(x, y)
			var q := b.get_pixel(x, y)
			if absf(p.r - q.r) > PR_PIXEL_TOLERANCE or absf(p.g - q.g) > PR_PIXEL_TOLERANCE or absf(p.b - q.b) > PR_PIXEL_TOLERANCE:
				n += 1
	return n


# Pumps frames (wall-clock bound; the deadline binds the pass) until PR_STABLE_FRAMES consecutive frames hold the
# phase's predicate, then captures the last one. {} on failure.
func _pr_capture(source, with_world: bool, with_object: bool, painterly: bool, deadline: int, what: String) -> Dictionary:
	var stable := 0
	var first := {}
	var last := {}
	var previous_frame := -1
	var renderer: GaussianSplatRenderer = null
	var why := "no renderer"
	while stable < PR_STABLE_FRAMES:
		await RenderingServer.frame_post_draw
		if not _check(Time.get_ticks_msec() < deadline, "%s: deadline passed (stable=%d, last: %s)" % [what, stable, why]):
			return {}
		renderer = source.get_renderer()
		if renderer == null:
			stable = 0
			continue
		var st := renderer.get_render_stats()
		for key in PR_STAT_KEYS:
			if not _check(st.has(key), "%s: missing renderer field %s" % [what, key]):
				return {}
		why = "reason=%s world=%s instances=%s painterly_enabled=%s refusal=%s" % [st["hlod_reason"],
				st["hlod_world_draw_records"], st["hlod_instance_draw_records"], st["painterly_enabled"], st["painterly_refusal_reason"]]
		var ok := (not with_object or int(st["hlod_instance_draw_records"]) > 0) and bool(st["painterly_enabled"]) == painterly
		if with_world:
			ok = ok and str(st["hlod_reason"]) == "active" and int(st["hlod_world_draw_records"]) > 0
		var frame := int(st["frame_count"])
		if not ok or (previous_frame >= 0 and frame != previous_frame + 1):
			stable = 0
			first = {}
			previous_frame = frame if ok else -1
			continue
		previous_frame = frame
		if first.is_empty():
			first = st
		last = st
		stable += 1
	var img := get_root().get_texture().get_image()
	if not _check(img != null and not img.is_empty(), "%s: capture missing" % what):
		return {}
	return {"renderer": renderer, "first": first, "last": last, "image": img}


func _pr_run(mode: String) -> bool:
	var deadline := Time.get_ticks_msec() + PR_TIMEOUT_MSEC
	var what := "painterly refusal (%s)" % mode
	var with_world := mode != "no_world"
	var with_object := mode != "paged"
	var world: GaussianSplatWorld = null
	if with_world:
		world = _wi_wall(mode == "paged")
		if not _check(world != null, "%s: wall world bake/load failed" % what):
			return false
	var scene := Node3D.new()
	get_root().add_child(scene)
	_scene = scene
	var camera := Camera3D.new()
	camera.fov = 60.0
	camera.near = 0.1
	camera.far = 100.0
	scene.add_child(camera)
	camera.make_current()
	var source = null
	if with_world:
		var world_node := GaussianSplatWorld3D.new()
		world_node.set_auto_apply_on_ready(false)
		world_node.world = world
		world_node.set_hlod_tau_px(0.5)
		scene.add_child(world_node)
		world_node.apply_world()
		source = world_node
	var ball: GaussianSplatNode3D = null
	if with_object:
		ball = GaussianSplatNode3D.new()
		ball.set_splat_asset(_wi_ball(Color(0, 1, 0), 7))
		ball.position = Vector3(0.0, 0.0, WI_FRONT_Z)
		scene.add_child(ball)
	if source == null:
		source = ball
	var off := await _pr_capture(source, with_world, with_object, false, deadline, what + ", painterly off")
	if off.is_empty():
		return false
	var renderer: GaussianSplatRenderer = off["renderer"]
	# Painterly as a scene authors it: on the node (painterly/enabled) and on the renderer (painterly/enabled). The
	# node re-pushes its own flag whenever it re-applies its renderer settings (renderer-wide, #329 P2 gate: forced
	# off while the renderer also draws other content), so the node is set first and the renderer after it.
	if ball != null:
		ball.set("painterly/enabled", true)
	renderer.set_painterly_enabled(true)
	var on := await _pr_capture(source, with_world, with_object, true, deadline, what + ", painterly on")
	if ball != null:
		ball.set("painterly/enabled", false)
	renderer.set_painterly_enabled(false)
	if on.is_empty():
		return false
	var off_first: Dictionary = off["first"]
	var off_last: Dictionary = off["last"]
	var on_first: Dictionary = on["first"]
	var on_last: Dictionary = on["last"]
	var off_img: Image = off["image"]
	var on_img: Image = on["image"]
	# Keep both captures (visual evidence; a human judges them).
	for pair in [["off", off_img], ["on", on_img]]:
		var png := "user://painterly_refusal_%s_%s.png" % [mode, pair[0]]
		if not _check((pair[1] as Image).save_png(png) == OK, "%s: cannot save the %s capture" % [what, pair[0]]):
			return false
		_metrics["painterly_refusal_%s_%s_png" % [mode, pair[0]]] = ProjectSettings.globalize_path(png)
	var off_counts := _pr_count(off_img)
	var on_counts := _pr_count(on_img)
	var differing := _pr_differing(off_img, on_img)
	var pixels := off_img.get_width() * off_img.get_height()
	var refused_delta := int(on_last["painterly_refused_frames"]) - int(on_first["painterly_refused_frames"])
	var summary := {"off": {"hlod_reason": off_last["hlod_reason"], "refusal": off_last["painterly_refusal_reason"],
			"refused_frames": off_last["painterly_refused_frames"], "counts": off_counts},
			"on": {"hlod_reason": on_last["hlod_reason"], "refusal": on_last["painterly_refusal_reason"],
			"refused_frames": on_last["painterly_refused_frames"], "refused_delta": refused_delta,
			"stage_raster_painterly": on_last["stage_raster_painterly"],
			"hlod_streaming": on_last["hlod_streaming"], "counts": on_counts},
			"differing_pixels": differing, "pixels": pixels}
	_metrics["painterly_refusal_" + mode] = summary
	# Off: no refusal is reported and nothing is counted.
	if not _check(str(off_last["painterly_refusal_reason"]) == "", "%s: a refusal reported with painterly off (%s)" % [what, str(summary)]):
		return false
	if not _check(int(off_last["painterly_refused_frames"]) == int(off_first["painterly_refused_frames"]), "%s: the refusal counter moved with painterly off" % what):
		return false
	# On: the reason is the one key, every judged frame was counted, and the painterly path never ran.
	if not _check(str(on_last["painterly_refusal_reason"]) == PR_REFUSAL, "%s: painterly on without the refusal reason (%s)" % [what, str(summary)]):
		return false
	if not _check(refused_delta >= PR_STABLE_FRAMES - 1, "%s: the refusal counter counted %d of %d consecutive painterly frames" % [what, refused_delta, PR_STABLE_FRAMES - 1]):
		return false
	if not _check(not bool(on_last["stage_raster_painterly"]), "%s: stage_raster_painterly reports the removed pass" % what):
		return false
	# The world keeps its route (a paged world stays paged and streams) and the frame is not empty.
	if with_world:
		if not _check(int(on_counts["wall"]) >= pixels / 4, "%s: the world is not drawn under painterly (%s)" % [what, str(summary)]):
			return false
		if mode == "paged" and not _check(world.has_hlod_paged_source() and bool(on_last["hlod_streaming"]), "%s: the paged world left the streamed route (%s)" % [what, str(summary)]):
			return false
	if with_object and not _check(int(on_counts["instance"]) > 0, "%s: the object is not drawn under painterly (%s)" % [what, str(summary)]):
		return false
	if not _check((not with_object or int(off_counts["instance"]) > 0) and (not with_world or int(off_counts["wall"]) >= pixels / 4), "%s: the painterly-off control frame is not drawn (%s)" % [what, str(summary)]):
		return false
	# No effect: the painterly frame is the frame without painterly.
	if not _check(differing <= int(PR_MAX_DIFFER_RATIO * pixels), "%s: painterly changed %d of %d pixels (%s)" % [what, differing, pixels, str(summary)]):
		return false
	_scene = null
	scene.queue_free()
	await RenderingServer.frame_post_draw
	await RenderingServer.frame_post_draw
	return true


func _run_painterly_refusal_proof() -> bool:
	for mode in ["whole", "paged", "no_world"]:
		if not await _pr_run(mode):
			return false
	return true
