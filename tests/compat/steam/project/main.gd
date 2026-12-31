extends Node


func _ready() -> void:
	if not Engine.has_singleton("RAHGameRegistry"):
		print("Steam compat game quit")
		get_tree().quit()
