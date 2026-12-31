extends Node3D

@onready var player: AnimationPlayer = $Star/AnimationPlayer


func _unhandled_key_input(event: InputEvent) -> void:
	if not event is InputEventKey or not event.pressed or event.echo:
		return
	match event.keycode:
		KEY_SPACE:
			if player.is_playing():
				player.pause()
			else:
				player.play()
		KEY_LEFT, KEY_RIGHT:
			var step := 0.1 if event.keycode == KEY_RIGHT else -0.1
			player.pause()
			player.seek(wrapf(player.current_animation_position + step, 0.0, player.current_animation_length), true)
		KEY_R:
			player.play(&"scatter")
			player.seek(0.0, true)
