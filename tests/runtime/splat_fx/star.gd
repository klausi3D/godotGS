extends Node3D

# One Gaussian, shared by a fixed pool. Neither seeking nor replay allocates
# more nodes. All poses are evaluated from the original eight-pointed star.
const COUNT := 32
const GLOW := Color(0.08, 0.42, 0.12)
const REACH := [2.05, 1.56, 1.82, 1.37]
var _sparks: Array[GaussianSplatNode3D] = []

@export_range(0.0, 1.0) var progress := 0.0:
	set(value):
		progress = clampf(value, 0.0, 1.0)
		for i in _sparks.size():
			_sparks[i].position = _pose(i)

@export_range(0.0, 1.0) var flare := 0.0:
	set(value):
		flare = clampf(value, 0.0, 1.0)
		for spark in _sparks:
			spark.emission = GLOW * flare


func _ready() -> void:
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(1)
	asset.set_positions(PackedFloat32Array([0, 0, 0]))
	asset.set_scales(PackedFloat32Array([0.055, 0.055, 0.055]))
	asset.set_rotations(PackedFloat32Array([0, 0, 0, 1]))
	asset.set_sh_dc_coefficients(PackedFloat32Array([0.45, -0.22, -0.46]))
	asset.set_opacity_logits(PackedFloat32Array([6.0]))
	for i in COUNT:
		var spark := GaussianSplatNode3D.new()
		spark.splat_asset = asset
		spark.position = _pose(i)
		spark.emission = GLOW * flare
		add_child(spark)
		_sparks.append(spark)


func _corner(index: int) -> Vector3:
	var radius := 0.47
	if index % 2 == 0:
		radius = 1.20 if index % 4 == 0 else 0.92
	return Vector3.RIGHT.rotated(Vector3.BACK, TAU * index / 16.0) * radius


func _pose(index: int) -> Vector3:
	var start := _corner(index >> 1)
	if index % 2:
		start = start.lerp(_corner((index >> 1) + 1), 0.5)
	var angle := TAU * index / COUNT
	var end := Vector3.RIGHT.rotated(Vector3.BACK, angle) * float(REACH[index % 4])
	end.z = 0.45 * sin(3.0 * angle)
	var twist := sin(PI * progress) * PI / 12.0
	return start.lerp(end, progress).rotated(Vector3.BACK, twist)
