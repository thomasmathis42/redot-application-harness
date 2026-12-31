extends Node

# The tools level creates this orchestration in the sandbox; stock runs only check the classes.
const TOOL_SCRIPT := "res://compat_script.torch"

var _status := {}


func _ready() -> void:
	if not ResourceLoader.exists(TOOL_SCRIPT):
		var resource := Orchestration.new()
		if resource == null:
			push_error("Orchestration class is missing.")
	else:
		var node := Node.new()
		node.name = "Scripted"
		node.set_script(load(TOOL_SCRIPT))
		add_child(node)
		var before: Variant = node.get("counter")
		node.call("compat_function")
		_status = {"source": TOOL_SCRIPT, "before": before, "after": node.get("counter")}
		if _status.after != 7:
			push_error("Orchestration function did not set counter.")
	if Engine.has_singleton("RAHGameRegistry"):
		Engine.get_singleton("RAHGameRegistry").call("register_game_tool", {
			"name": "compat_orchestration_status",
			"description": "Report the orchestration-scripted node's counter before and after calling its function.",
			"input_schema": {"type": "object", "properties": {}, "additionalProperties": false},
			"annotations": {"readOnlyHint": true},
			"requires": []
		}, _orchestration_status)
	else:
		print("Orchestrator compat game quit")
		get_tree().quit()


func _orchestration_status(_args: Dictionary) -> Dictionary:
	return _status
