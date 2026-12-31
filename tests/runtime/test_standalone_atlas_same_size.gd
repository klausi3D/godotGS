extends "test_standalone_atlas_replacement.gd"

# Both nodes switch together under 63 MiB, twice, to a new shared asset of
# unchanged size. No frame may be refused.


func _scenario() -> String:
	return "Standalone Atlas Same Size"


func _arguments() -> PackedStringArray:
	return ["same"]
