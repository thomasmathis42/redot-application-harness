extends Node2D

@export var speed: float = 120.0

var _time: float = 0.0


func _process(delta: float) -> void:
	_time += delta
	position.x = sin(_time) * speed
