extends Node

## Calls a method on a null value once, on this physics frame, to produce a runtime error.
@export var frame: int = 10

var _count: int = 0


func _physics_process(_delta: float) -> void:
	_count += 1
	if _count == frame:
		var missing: Node = null
		missing.queue_free()
