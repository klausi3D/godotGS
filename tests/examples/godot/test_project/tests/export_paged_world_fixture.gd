extends SceneTree

## Writes the synthetic V4 paged world the paged-world export smoke ships in its PCK (#1632).
##
## Run by `tests/runtime/run_export_smoke.py --paged-world` with the EDITOR binary, before the
## project is imported:
##
##     <editor> --headless --path <test_project> --script res://tests/export_paged_world_fixture.gd
##
## The world is a flat, coloured ground plane, large enough that a camera high above it needs only
## the coarse levels of the HLOD tree while a camera close to one corner needs leaves the first
## view never asked for. That difference is what lets the probe tell paging from a start image:
## the leaves near the corner can only arrive through page reads after the camera moved.
##
## Deterministic: fixed grid, no random numbers. Positions are dyadic (multiples of 1/4), so every
## leaf centre round-trips exactly, which save_hlod_paged() requires.

const OUTPUT_PATH := "res://tests/fixtures/export_paged_world.gsplatworld"
const MARKER := "[EXPORT_PAGED_FIXTURE]"
const GRID := 384
const SPACING := 0.5
const SH_C0 := 0.28209479177387814


func _init() -> void:
	call_deferred("_run")


func _dc(c: Color) -> PackedFloat32Array:
	return PackedFloat32Array([(c.r - 0.5) / SH_C0, (c.g - 0.5) / SH_C0, (c.b - 0.5) / SH_C0])


func _run() -> void:
	var count := GRID * GRID
	var data := GaussianData.new()
	data.resize(count)
	var positions := PackedVector3Array()
	var scales := PackedVector3Array()
	var rotations: Array[Quaternion] = []
	var opacities := PackedFloat32Array()
	var coefficients := PackedFloat32Array()
	var half := float(GRID) * SPACING * 0.5
	for iz in range(GRID):
		for ix in range(GRID):
			positions.append(Vector3(float(ix) * SPACING - half, 0.0, float(iz) * SPACING - half))
			scales.append(Vector3(0.375, 0.0625, 0.375))
			rotations.append(Quaternion())
			opacities.append(0.95)
			# 8 m checker tiles in two saturated colours plus a gradient, so every view has contrast.
			var tile := (int(ix * SPACING / 8.0) + int(iz * SPACING / 8.0)) % 2
			var t := float(ix) / float(GRID - 1)
			var colour := Color(0.9, 0.35 + 0.4 * t, 0.15) if tile == 0 else Color(0.15, 0.45 + 0.4 * t, 0.9)
			coefficients.append_array(_dc(colour))
	data.set_positions(positions)
	data.set_scales(scales)
	data.set_rotations(rotations)
	data.set_opacities(opacities)
	data.set_spherical_harmonics(coefficients)

	var world := GaussianSplatWorld.new()
	world.gaussian_data = data
	if world.bake_hlod() != OK or not world.has_hlod_tree():
		print("%s failed: HLOD bake" % MARKER)
		quit(1)
		return
	if world.save_hlod_paged(OUTPUT_PATH) != OK:
		print("%s failed: save_hlod_paged(%s)" % [MARKER, OUTPUT_PATH])
		quit(1)
		return
	var check: GaussianSplatWorld = ResourceLoader.load(OUTPUT_PATH, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE)
	if check == null or not check.has_hlod_paged_source():
		print("%s failed: %s did not load back as a paged world" % [MARKER, OUTPUT_PATH])
		quit(1)
		return
	print("%s ok path=%s splats=%d bytes=%d" % [MARKER, OUTPUT_PATH, count, FileAccess.get_size(OUTPUT_PATH)])
	quit(0)
