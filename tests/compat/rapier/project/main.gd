extends Node

func _ready() -> void:
	var manager = StateManager2D.new()
	add_child(manager)
	if not Engine.has_singleton("RAHGameRegistry"):
		print("Rapier compat game quit")
		get_tree().quit()
