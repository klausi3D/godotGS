@tool
extends EditorPlugin

# The part of tests/runtime/test_world_export_exit_code.gd that exports from inside a running editor, as its export dialog does.
# Without the argument "export_inside" the plugin does nothing.

const MARK := "[EXPORT_INSIDE]"


class PackPlatform extends EditorExportPlatformExtension:
	func _get_name() -> String:
		return "Pack Only"

	func _get_os_name() -> String:
		return "Pack"

	func _get_platform_features() -> PackedStringArray:
		return []

	func _get_preset_features(_preset: EditorExportPreset) -> PackedStringArray:
		return []

	func _get_export_options() -> Array[Dictionary]:
		return []

	func _get_logo() -> Texture2D:
		return ImageTexture.create_from_image(Image.create_empty(1, 1, false, Image.FORMAT_RGBA8))


func _enter_tree() -> void:
	if "export_inside" in OS.get_cmdline_user_args():
		_run.call_deferred()


func _run() -> void:
	while EditorInterface.get_resource_filesystem().is_scanning():
		await get_tree().process_frame
	var platform := PackPlatform.new()
	add_export_platform(platform)
	var error := platform.export_pack(platform.create_preset(), false, "res://inside.pck")
	var errors := []
	for i in platform.get_message_count():
		if platform.get_message_type(i) == EditorExportPlatform.EXPORT_MESSAGE_ERROR:
			errors.append(platform.get_message_text(i))
	print("%s %s" % [MARK, JSON.stringify({"error": error, "errors": errors})])
	remove_export_platform(platform)
	get_tree().quit()
