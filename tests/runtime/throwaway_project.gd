extends RefCounted

# Copies an editor project template to a private directory and removes it again. A scenario that starts an editor must not run
# it in the repository: the editor writes .godot, .import files and scenes.


static func copy(from: String, to: String) -> bool:
	if DirAccess.make_dir_recursive_absolute(to) != OK:
		return false
	for name in DirAccess.get_directories_at(from):
		if not name.begins_with(".") and not copy(from.path_join(name), to.path_join(name)):
			return false
	for name in DirAccess.get_files_at(from):
		if DirAccess.copy_absolute(from.path_join(name), to.path_join(name)) != OK:
			return false
	return true


static func remove(path: String) -> void:
	for name in DirAccess.get_directories_at(path):
		remove(path.path_join(name))
	var directory := DirAccess.open(path)
	if directory != null:
		directory.include_hidden = true
		for name in directory.get_directories():
			remove(path.path_join(name))
		for name in directory.get_files():
			directory.remove(name)
	DirAccess.remove_absolute(path)
