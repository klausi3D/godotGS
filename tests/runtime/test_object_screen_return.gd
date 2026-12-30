extends "test_object_screen_coverage_unthinned.gd"

# Four disappearances across the cutoff. Each return has to be complete in its
# first frame, although the last count read back from the GPU is still zero.


func _scenario() -> String:
	return "Object Screen Return"


func _arguments() -> PackedStringArray:
	return ["160", "reentry"]
