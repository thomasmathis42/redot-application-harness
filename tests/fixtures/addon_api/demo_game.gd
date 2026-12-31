extends Node

var score: int = 0

func _ready() -> void:
	if Engine.has_singleton("RAHGameRegistry"):
		var registry: Object = Engine.get_singleton("RAHGameRegistry")
		registry.call("register_game_tool", {
			"name": "rah_demo_score_add",
			"description": "Add to the fixture score.",
			"input_schema": {"type": "object", "properties": {"amount": {"type": "integer"}, "write": {"type": "boolean"}}, "required": ["amount"]},
		}, _score_add)

func _score_add(args: Dictionary) -> Dictionary:
	score += int(args["amount"])
	if bool(args.get("write", false)):
		var file: FileAccess = FileAccess.open("res://demo_game_out.txt", FileAccess.WRITE)
		file.store_string(str(score))
	return {"score": score}

func _exit_tree() -> void:
	print("RAH addon fixture game quit")
