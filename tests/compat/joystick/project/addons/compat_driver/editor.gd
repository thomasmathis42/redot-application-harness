@tool
extends EditorPlugin

func _enter_tree() -> void:
	_run.call_deferred()

func _run() -> void:
	if Engine.has_singleton("RAHRegistry"):
		return
	await get_tree().create_timer(1.0).timeout
	while EditorInterface.get_resource_filesystem().is_scanning():
		await get_tree().process_frame
	print("Cuedot Joystick compat editor quit")
	get_tree().quit()
