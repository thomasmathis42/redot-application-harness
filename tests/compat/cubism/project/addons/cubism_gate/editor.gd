@tool
extends EditorPlugin

var _registry: Object

func _enter_tree() -> void:
	if Engine.has_singleton("RAHRegistry") and OS.get_environment("RAH_TEST_TOOLS") == "1":
		_registry = Engine.get_singleton("RAHRegistry")
		_registry.register_tool({
			"name": "cubism_gate_set_plugin", "description": "Toggle the fixture's opt-in plugin through the editor API.",
			"input_schema": {"type": "object", "properties": {"enabled": {"type": "boolean"}},
				"required": ["enabled"], "additionalProperties": false}
		}, _set_plugin)
	_run.call_deferred()

func _exit_tree() -> void:
	if is_instance_valid(_registry):
		_registry.unregister_tools("cubism_gate")

func _set_plugin(args: Dictionary, _context: Variant) -> Dictionary:
	EditorInterface.set_plugin_enabled("gd_cubism", args.enabled)
	# Finish the editor's pending config save inside this lifecycle transaction,
	# before the gate snapshots subsequent read/refusal calls.
	var saved := ProjectSettings.save()
	return {"enabled": EditorInterface.is_plugin_enabled("gd_cubism"), "saved": saved == OK}

func _run() -> void:
	if Engine.has_singleton("RAHRegistry"):
		return
	await get_tree().create_timer(1.0).timeout
	while EditorInterface.get_resource_filesystem().is_scanning():
		await get_tree().process_frame
	var input: Dictionary = JSON.parse_string(FileAccess.get_file_as_string("res://fixture.json"))
	var tracker := get_tree().root.find_child("CubismDependencies", true, false)
	if tracker == null or not ClassDB.class_exists("CubismModelImporter"):
		push_error("Cubism native editor plugin did not load.")
		get_tree().quit(1)
		return
	if not FileAccess.file_exists("res://baseline.res"):
		if CubismModelImporter.import_model_with_options(input.model, "res://baseline.res", {}) != OK:
			get_tree().quit(1)
			return
	var model := ResourceLoader.load("res://baseline.res", "CubismModelResource", ResourceLoader.CACHE_MODE_IGNORE)
	if model == null or not CubismExportValidator.validate_file("res://baseline.res").ok:
		push_error("Cubism stock baseline failed validation.")
		get_tree().quit(1)
		return
	print("Cubism gate editor quit")
	get_tree().quit()
