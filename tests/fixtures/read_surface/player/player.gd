extends CharacterBody2D

@export var speed: float = 120.0


func _physics_process(_delta: float) -> void:
	var direction := Input.get_axis(&"ui_left", &"ui_right")
	velocity.x = direction * speed
	move_and_slide()
