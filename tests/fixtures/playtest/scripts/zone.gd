extends Area2D

## What entering this zone means for the game: "win" or "loss".
@export var outcome: String = "win"


func _ready() -> void:
	body_entered.connect(_on_body_entered)


func _on_body_entered(body: Node2D) -> void:
	if body.name == &"Player":
		GameState.finish(outcome)
