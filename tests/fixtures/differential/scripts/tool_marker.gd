@tool
extends Node2D

@export var ready_count: int = 0

func _ready() -> void:
	ready_count = 1
	position = Vector2(12, 34)
