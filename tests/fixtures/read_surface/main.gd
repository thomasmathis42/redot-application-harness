extends Node2D

var collected: int = 0


func _on_pickup_body_entered(_body: Node2D) -> void:
	collected += 1
