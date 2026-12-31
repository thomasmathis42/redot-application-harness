@tool
extends EditorPlugin

signal resume_job

func _enter_tree() -> void:
	if not Engine.has_singleton("RAHRegistry"):
		return
	var registry: Object = Engine.get_singleton("RAHRegistry")
	_register(registry, "rah_demo_echo", "Echo a message.", _echo, true, {"message": {"type": "string"}}, ["message"])
	_register(registry, "rah_demo_fail", "Log a failure.", _fail, true)
	_register(registry, "rah_demo_write", "Write a fixture file.", _write, false)
	_register(registry, "rah_demo_slow", "Run a cancellable job.", _slow, true, {"suspend": {"type": "boolean"}}, [], true)
	_register(registry, "rah_demo_slow_write", "Run a cancellable write job.", _slow_write, false, {}, [], true)
	_register(registry, "rah_demo_net", "A network capability fixture.", _echo, true, {}, [], false, ["network"])
	if not OS.has_environment("RAH_ADDON_CLEAN_CHECK"):
		_register(registry, "other_name", "Invalid fixture name.", _echo, true)

func _exit_tree() -> void:
	if Engine.has_singleton("RAHRegistry"):
		Engine.get_singleton("RAHRegistry").call("unregister_tools", "rah_demo")
	print("RAH addon fixture editor quit")

func _register(registry: Object, name: String, description: String, handler: Callable, read_only: bool, properties: Dictionary = {}, required: Array = [], long_running: bool = false, requirements: Array = []) -> void:
	registry.call("register_tool", {
		"name": name, "description": description,
		"input_schema": {"type": "object", "properties": properties, "required": required},
		"annotations": {"readOnlyHint": read_only},
		"long_running": long_running, "requires": requirements,
	}, handler)

func _echo(args: Dictionary) -> Dictionary:
	return args

func _fail(_args: Dictionary) -> void:
	push_error("RAH demo failure")

func _write(_args: Dictionary) -> Dictionary:
	var file: FileAccess = FileAccess.open("res://demo_out.txt", FileAccess.WRITE)
	file.store_string("RAH demo\n")
	return {"path": "res://demo_out.txt"}

func _slow(args: Dictionary, ctx: Object) -> Dictionary:
	if bool(args.get("suspend", false)):
		ctx.call("report_progress", 0.25, "Suspended")
		await resume_job
		return {"resumed": true}
	for step: int in range(60):
		ctx.call("report_progress", float(step) / 60.0, "Working")
		await get_tree().process_frame
		if bool(ctx.call("is_cancelled")):
			return {"cancelled": true}
	return {"done": true}

func _slow_write(args: Dictionary, ctx: Object) -> Dictionary:
	var result: Dictionary = await _slow(args, ctx)
	if not result.has("cancelled"):
		return _write(args)
	return result
