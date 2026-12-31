extends Node

var hover := ""
var motions := ""
var wheel := ""
var contacts := ""
var dropped := ""
var slider := HSlider.new()
var panel := ScrollContainer.new()


func _ready() -> void:
	var window := get_window()
	window.content_scale_size = Vector2i(800, 400)
	window.content_scale_aspect = Window.CONTENT_SCALE_ASPECT_KEEP
	window.content_scale_mode = Window.CONTENT_SCALE_MODE_CANVAS_ITEMS
	slider.name = "Slider"
	slider.position = Vector2(100, 80)
	slider.size = Vector2(400, 40)
	slider.mouse_entered.connect(func() -> void: hover += "+")
	slider.mouse_exited.connect(func() -> void: hover += "-")
	add_child(slider)
	var source := Control.new()
	source.position = Vector2(550, 150)
	source.size = Vector2(100, 100)
	source.set_drag_forwarding(_take, Callable(), Callable())
	add_child(source)
	var target := Control.new()
	target.position = Vector2(650, 150)
	target.size = Vector2(100, 100)
	target.set_drag_forwarding(Callable(), _accept, _drop)
	add_child(target)
	panel.name = "Panel"
	panel.position = Vector2(100, 200)
	panel.size = Vector2(400, 160)
	add_child(panel)
	var content := Control.new()
	content.custom_minimum_size = Vector2(1200, 800)
	content.mouse_filter = Control.MOUSE_FILTER_IGNORE
	panel.add_child(content)


func _take(_at: Vector2) -> Variant:
	return "parcel"


func _accept(at: Vector2, data: Variant) -> bool:
	return data == "parcel" and Rect2(0, 0, 100, 100).has_point(at)


func _drop(at: Vector2, data: Variant) -> void:
	dropped += "%s:%d,%d" % [data, roundi(at.x), roundi(at.y)]


func _input(event: InputEvent) -> void:
	if event.device == InputEvent.DEVICE_ID_EMULATION:
		return
	if event is InputEventMouseMotion:
		motions += "%d:%d,%d " % [event.button_mask, roundi(event.relative.x), roundi(event.relative.y)]
	elif event is InputEventMouseButton and event.button_index >= MOUSE_BUTTON_WHEEL_UP:
		wheel += "%s%d/%d " % ["+" if event.pressed else "-", event.button_index, roundi(event.factor * 10)]
	elif event is InputEventScreenTouch:
		contacts += "%s%d " % ["+" if event.pressed else "-", event.index]
	elif event is InputEventScreenDrag:
		contacts += "%d:%d,%d " % [event.index, roundi(event.relative.x), roundi(event.relative.y)]
