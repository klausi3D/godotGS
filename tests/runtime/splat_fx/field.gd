extends Node3D

# The moving sphere reaches both colours. Only the gold sparks are in
# its explicit scope. The four blue controls share the same Gaussian.
@onready var _field: SphereEffector3D = $Push
var _angle := 0.0


func _ready() -> void:
	$Demo.set_process_unhandled_key_input(false)
	var player: AnimationPlayer = $Demo/Star/AnimationPlayer
	player.pause()
	player.seek(0.0, true)
	var asset: GaussianSplatAsset
	for child in $Demo/Star.get_children():
		if child is GaussianSplatNode3D:
			_isolate(child)
			asset = child.splat_asset
	for i in 4:
		var control := GaussianSplatNode3D.new()
		control.splat_asset = asset
		control.position = Vector3(1.1, 0.18, 0).rotated(Vector3.BACK, i * PI / 2)
		control.tint = Color(0.04, 0.55, 1.0)
		control.tint_strength = 1.0
		_isolate(control)
		$Controls.add_child(control)


func _isolate(spark: GaussianSplatNode3D) -> void:
	spark.set_wind_override_enabled(true)
	spark.set_wind_enabled(false)
	spark.set_scene_effectors_enabled(true)


func _process(delta: float) -> void:
	set_angle(_angle + delta * TAU / 8.0)


func set_angle(radians: float) -> void:
	_angle = fposmod(radians, TAU)
	_field.position = Vector3.RIGHT.rotated(Vector3.BACK, _angle) * 1.1


func _unhandled_key_input(event: InputEvent) -> void:
	if not event is InputEventKey or not event.pressed or event.echo:
		return
	match event.keycode:
		KEY_SPACE:
			set_process(not is_processing())
		KEY_F:
			_field.enabled = not _field.enabled
		KEY_R:
			set_angle(0.0)
