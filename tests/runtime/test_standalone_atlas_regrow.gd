extends "test_standalone_atlas_replacement.gd"

# The same swap under 63 MiB, followed by a larger shared asset at frame 56.


func _scenario() -> String:
	return "Standalone Atlas Regrow"


func _regrows() -> bool:
	return true
