extends Node

func _ready() -> void:
	var model := load("res://baseline.res")
	if not ClassDB.class_exists("CubismModelResource") or model == null or model.get_class() != "CubismModelResource":
		push_error("Cubism extension resource did not load.")
		get_tree().quit(1)
		return
	print("Cubism gate game quit")
	get_tree().quit()
