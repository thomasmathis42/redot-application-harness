extends CharacterBody2D

@export var speed: float = 200.0

var idle_ticks: int = 0


func _ready() -> void:
	var transient := Node2D.new()
	transient.name = "Transient"
	add_child(transient)
	var falling := RigidBody2D.new()
	falling.name = "Falling"
	falling.can_sleep = false
	add_child(falling)


func _process(_delta: float) -> void:
	idle_ticks += 1


func _physics_process(_delta: float) -> void:
	if GameState.frames == 3:
		$Transient.queue_free()
	velocity = Vector2(Input.get_axis(&"move_left", &"move_right") * speed, 0.0)
	move_and_slide()
