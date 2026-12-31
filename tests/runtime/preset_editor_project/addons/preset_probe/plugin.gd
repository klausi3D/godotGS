@tool
extends EditorPlugin

const MARK := "[PRESET_UNDO]"
const PRESET := &"quality/preset"
const CUSTOM := GaussianSplatNode3D.QUALITY_CUSTOM
const PERFORMANCE := GaussianSplatNode3D.QUALITY_PERFORMANCE
const ORIGINAL := [CUSTOM, 1.375, 143000]
const FAST := [PERFORMANCE, 2.0, 200000]
var _failed := false


func _enter_tree() -> void:
	if OS.get_cmdline_user_args().has("preset-probe"):
		get_tree().create_timer(60.0).timeout.connect(func() -> void:
			_check(false, "editor probe timed out")
			get_tree().quit(1))
		_run.call_deferred()


func _check(condition: bool, label: String) -> void:
	if not condition:
		_failed = true
	print(MARK, " ok " if condition else " FAIL ", label)


func _matches(node: GaussianSplatNode3D, expected: Array) -> bool:
	return node != null and [node.get_quality_preset(), node.get_lod_bias(), node.get_max_splat_count()] == expected \
			and node.get_max_render_distance() == 231.0


func _round_trip(node: GaussianSplatNode3D, scene_name: String, expected: Array) -> bool:
	var path := "res://%s.tscn" % scene_name
	var scene := PackedScene.new()
	if scene.pack(node) != OK or ResourceSaver.save(scene, path) != OK:
		return false
	var loaded := ResourceLoader.load(path, "PackedScene", ResourceLoader.CACHE_MODE_IGNORE) as PackedScene
	var copy := loaded.instantiate() as GaussianSplatNode3D if loaded else null
	var ok := _matches(copy, expected)
	if copy:
		copy.free()
	return ok


func _choose(inspector: EditorInspector, node: GaussianSplatNode3D, button: bool, preset: int) -> bool:
	if button:
		# Find the shortcut by its bound node and preset, independent of editor language.
		for control in inspector.find_children("*", "Button", true, false):
			for connection in control.get_signal_connection_list(&"pressed"):
				var callback: Callable = connection["callable"]
				if callback.get_bound_arguments() == [node.get_instance_id(), preset]:
					control.emit_signal(&"pressed")
					return true
	else:
		for control in inspector.find_children("*", "EditorProperty", true, false):
			var prop := control as EditorProperty
			if prop.get_edited_object() == node and prop.get_edited_property() == PRESET:
				prop.emit_changed(PRESET, preset)
				return true
	return false


func _exercise(kind: String) -> void:
	var node := GaussianSplatNode3D.new()
	node.name = "Sample"
	node.set_max_render_distance(231.0)
	node.set_quality_preset(CUSTOM)
	node.set_lod_bias(ORIGINAL[1])
	node.set_max_splat_count(ORIGINAL[2])
	var inspector := EditorInspector.new()
	add_child(inspector)
	inspector.edit(node)
	var manager := get_undo_redo()
	var id := manager.get_object_history_id(node)
	_check(_matches(node, ORIGINAL), kind + " initial")
	var applied := _choose(inspector, node, kind == "button", PERFORMANCE)
	_check(applied and _matches(node, FAST), kind + " performance")
	var expected := FAST
	if kind == "merged":
		# Two immediate enum edits in the same Inspector. The intermediate
		# Performance action disappears, but Custom must keep its values.
		expected = [CUSTOM, 2.0, 200000]
		_check(_choose(inspector, node, false, CUSTOM) and _matches(node, expected), kind + " custom")
	var history := manager.get_history_undo_redo(id)
	_check(history != null and history.get_history_count() == 1, kind + " one action")
	_check(history != null and history.undo() and _matches(node, ORIGINAL), kind + " undo")
	_check(history != null and history.redo() and _matches(node, expected), kind + " redo")
	_check(_round_trip(node, kind + "_redo", expected), kind + " reload redo")
	_check(history != null and history.undo() and _matches(node, ORIGINAL), kind + " undo again")
	_check(_round_trip(node, kind + "_undo", ORIGINAL), kind + " reload undo")
	# The disposable project has no pending edit after undo. Bumping the
	# version here would leave a change with no action in the cleared stack.
	manager.clear_history(id, false)
	inspector.edit(null)
	inspector.free()
	node.free()


func _run() -> void:
	var deadline := Time.get_ticks_msec() + 30000
	await get_tree().process_frame
	while EditorInterface.get_resource_filesystem().is_scanning() and Time.get_ticks_msec() < deadline:
		await get_tree().process_frame
	if Time.get_ticks_msec() >= deadline:
		_check(false, "editor startup timed out")
	else:
		var node := GaussianSplatNode3D.new()
		node.set_max_render_distance(231.0)
		node.set_quality_preset(PERFORMANCE)
		node.set_lod_bias(ORIGINAL[1])
		node.set_max_splat_count(ORIGINAL[2])
		_check(_matches(node, FAST), "script respects the named preset")
		node.free()
		for kind in ["button", "dropdown", "merged"]:
			_exercise(kind)
	get_tree().quit(1 if _failed else 0)
