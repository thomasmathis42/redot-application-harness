extends Node


func _ready() -> void:
	var project_root := ProjectSettings.globalize_path("res://")
	if DirAccess.dir_exists_absolute(project_root.path_join(".git")):
		push_error("Git compat fixture unexpectedly contains a repository")
		get_tree().quit(1)
		return
	if not Engine.has_singleton("RAHGameRegistry"):
		print("Git compat game quit")
		get_tree().quit()
