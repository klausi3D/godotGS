extends "gs_combined_1_harness.gd"

# GS-COMBINED-1 plate variant for the painterly reference set (CLN-PT05-0, gap L1).
# Not a gate and not registered in run_runtime_validation.py; the verdict is never applied
# to its record. scripts/tools/painterly_reference/capture_plates.py runs it.
#
# The scene, the frames and the route settings are those of variant A or B (--route). Only
# the sun direction (--sun, default: the gate's Content.SUN_DIRECTION) and the output
# directory (--out-dir, required: plates never go to user://) differ. The record gains a
# "plate" block with the camera and sun of every saved frame.
#
#   godot --path tests/runtime/gs_combined_1_project --rendering-driver vulkan \
#         --script tests/runtime/gs_combined_1_plate_variant.gd -- \
#         --route A --out-dir DIR [--sun X,Y,Z]

var _plate_args := {}
var _plate_frames := {}


# Plates only use the single-view sequence. They do not require a tests-enabled binary.
func _requires_split_screen() -> bool:
	return false


func _plate() -> Dictionary:
	if not _plate_args.is_empty():
		return _plate_args
	var parsed := {"route": "", "out_dir": "", "sun": Content.SUN_DIRECTION, "sun_is_gate_default": true, "error": ""}
	var args := OS.get_cmdline_user_args()
	var i := 0
	while i < args.size() and parsed["error"] == "":
		var key: String = args[i]
		if i + 1 >= args.size():
			parsed["error"] = "missing value for %s" % key
			break
		var value: String = args[i + 1]
		match key:
			"--route":
				parsed["route"] = value
			"--out-dir":
				parsed["out_dir"] = value
			"--sun":
				var parts := value.split(",")
				if parts.size() != 3 or not (parts[0].is_valid_float() and parts[1].is_valid_float() and parts[2].is_valid_float()):
					parsed["error"] = "--sun needs X,Y,Z, got %s" % value
				else:
					var d := Vector3(float(parts[0]), float(parts[1]), float(parts[2]))
					# The light must travel downwards; a horizontal or upward sun lights nothing.
					if d.length() < 1e-6 or d.normalized().y > -0.05:
						parsed["error"] = "--sun must point downwards (normalised y <= -0.05), got %s" % value
					else:
						parsed["sun"] = d.normalized()
						parsed["sun_is_gate_default"] = false
			_:
				parsed["error"] = "unknown argument %s" % key
		i += 2
	if parsed["error"] == "" and not SCENARIOS.has(parsed["route"]):
		parsed["error"] = "--route must be A or B, got '%s'" % parsed["route"]
	if parsed["error"] == "" and str(parsed["out_dir"]).is_empty():
		parsed["error"] = "--out-dir is required"
	_plate_args = parsed
	return parsed


func _variant() -> String:
	var p := _plate()
	# The harness fails an unknown variant id before it touches the scene; the id names the error.
	return p["route"] if p["error"] == "" else "(plate arguments invalid: %s)" % p["error"]


func _scenario_name() -> String:
	return "GS-COMBINED-1 Plate %s" % _variant_id


func _sun_direction() -> Vector3:
	return _plate()["sun"]


func _output_dir() -> String:
	return str(_plate()["out_dir"])


static func _xform(t: Transform3D) -> Array:
	return [t.basis.x.x, t.basis.x.y, t.basis.x.z, t.basis.y.x, t.basis.y.y, t.basis.y.z,
			t.basis.z.x, t.basis.z.y, t.basis.z.z, t.origin.x, t.origin.y, t.origin.z]


func _on_screenshot(frame: int, path: String) -> void:
	_plate_frames[str(frame)] = {"path": path, "camera_transform": _xform(_camera.global_transform),
			"fov_deg": _camera.fov, "near_m": _camera.near, "far_m": _camera.far,
			"sun_transform": _xform(_sun.global_transform), "sun_energy": _sun.light_energy}


func _record_extras() -> Dictionary:
	var sun: Vector3 = _plate()["sun"]
	return {"plate": {"route": _variant_id, "sun_direction": [sun.x, sun.y, sun.z],
			"sun_is_gate_default": _plate()["sun_is_gate_default"], "view_size": [VIEW_SIZE.x, VIEW_SIZE.y],
			"transform_layout": "Transform3D as basis columns x, y, z then origin; the camera looks along -z",
			"frames": _plate_frames}}
