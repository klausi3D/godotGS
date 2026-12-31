extends "test_standalone_atlas_replacement.gd"

# The window grows under 72 MiB. The spare atlas space of the shared pair must
# give way: both objects draw again within 12 frames.


func _scenario() -> String:
	return "Standalone Atlas Resize"


func _arguments() -> PackedStringArray:
	return ["resize"]
