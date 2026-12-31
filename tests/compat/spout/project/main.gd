extends Node


func _ready() -> void:
	if not ClassDB.class_exists("SpoutViewport"):
		push_error("Spout compat node type is unavailable")
		get_tree().quit(1)
		return
	await get_tree().create_timer(0.05).timeout
	print("Spout compat game quit")
	get_tree().quit()
