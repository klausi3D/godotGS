extends "test_object_screen_coverage.gd"

# The same trip with every splat drawn. The sub-pixel thinning drops splats by
# a hash of the node's object id and can leave single probes dark (#2016), so
# the original can fail for a reason that has nothing to do with the cutoff.


func _scenario() -> String:
	return "Object Screen Coverage Unthinned"


func _arguments() -> PackedStringArray:
	return []


func _entered() -> void:
	_left.get_renderer().set_tiny_splat_screen_radius(0.0)


func _observe(frame: int) -> String:
	var renderer := _left.get_renderer()
	if renderer == null or renderer.get_tiny_splat_screen_radius() != 0.0:
		return "The sub-pixel thinning is not off"
	return super(frame)
