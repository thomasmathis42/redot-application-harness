extends Node

# The tools level creates this tree in the sandbox; stock runs build an equivalent one.
const TOOL_TREE := "res://compat_tree.tres"

var _player: BTPlayer
var _status := "running"
var _source := "code"
var _frames := 0


func _ready() -> void:
	var tree: BehaviorTree
	if ResourceLoader.exists(TOOL_TREE):
		tree = load(TOOL_TREE)
		_source = TOOL_TREE
	else:
		tree = BehaviorTree.new()
		tree.blackboard_plan = BlackboardPlan.new()
		var root := BTSequence.new()
		var wait := BTWait.new()
		wait.duration = 0.05
		root.add_child(wait)
		tree.root_task = root
	_player = BTPlayer.new()
	_player.update_mode = 1 # Physics
	_player.behavior_tree = tree
	_player.updated.connect(_on_updated)
	# A player created in code has no owner, so name the scene root explicitly.
	_player.set_scene_root_hint(self)
	add_child(_player)
	if Engine.has_singleton("RAHGameRegistry"):
		Engine.get_singleton("RAHGameRegistry").call("register_game_tool", {
			"name": "compat_tree_status",
			"description": "Report whether the fixture's behavior tree has finished.",
			"input_schema": {"type": "object", "properties": {}, "additionalProperties": false},
			"annotations": {"readOnlyHint": true},
			"requires": []
		}, _tree_status)


func _physics_process(_delta: float) -> void:
	_frames += 1
	if _status == "running" and _frames > 300:
		_finish("timeout")


func _on_updated(status: int) -> void:
	if _status != "running":
		return
	if status == BT.SUCCESS:
		_finish("success")
	elif status == BT.FAILURE:
		_finish("failure")


func _finish(status: String) -> void:
	_status = status
	_player.active = false
	if status != "success":
		push_error("Limbo compat tree ended with " + status)
	if not Engine.has_singleton("RAHGameRegistry"):
		if status == "success":
			print("Limbo compat game quit")
		get_tree().quit(0 if status == "success" else 1)


func _tree_status(_args: Dictionary) -> Dictionary:
	return {"status": _status, "source": _source}
