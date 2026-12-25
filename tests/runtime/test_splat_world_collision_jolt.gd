extends "test_splat_world_collision.gd"

# The same scene on Jolt Physics. The runner starts it with tests/runtime/splat_collision_jolt_project.


func _scenario() -> String:
	return "Splat World Collision Jolt"


func _engine() -> String:
	return "Jolt Physics"
