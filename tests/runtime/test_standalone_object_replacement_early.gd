extends "test_standalone_object_replacement.gd"

# The same swap immediately after draw 1, before the first counter arrives.


func _scenario() -> String:
	return "Early Standalone Object Replacement"


func _replaces_early() -> bool:
	return true
