extends Node

## Quits the game with an exit code on this physics frame.
@export var frame: int = 5
@export var exit_code: int = 3

var _count: int = 0


func _physics_process(_delta: float) -> void:
	_count += 1
	if _count == frame:
		get_tree().quit(exit_code)
