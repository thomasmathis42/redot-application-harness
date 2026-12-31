extends Node

## Switch from a wide to a tall logical viewport after the first click.
var samples: String = ""


func _ready() -> void:
	var window := get_window()
	window.content_scale_size = Vector2i(800, 400)
	window.content_scale_aspect = Window.CONTENT_SCALE_ASPECT_KEEP
	window.content_scale_mode = Window.CONTENT_SCALE_MODE_CANVAS_ITEMS


func _input(event: InputEvent) -> void:
	if event is InputEventMouseButton:
		var p: Vector2 = event.position
		samples += "%s%d,%d " % ["+" if event.pressed else "-", roundi(p.x), roundi(p.y)]
		if not event.pressed:
			get_window().content_scale_size = Vector2i(400, 800)
