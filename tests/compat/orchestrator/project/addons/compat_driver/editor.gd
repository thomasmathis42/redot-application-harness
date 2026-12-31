@tool
extends EditorPlugin

# A minimal text orchestration; saving it runs the Orchestrator's reload-on-save path in stock.
const SAVE_CHECK := "res://stock_save_check.torch"
const SAVE_CHECK_TEXT := """[orchestration type="OScript" load_steps=2 format=4]

[obj type="OScriptGraph" id="OScriptGraph_check"]
graph_name = &"EventGraph"
flags = 8

[resource]
base_type = &"Node"
graphs = Array[OScriptGraph]([SubResource("OScriptGraph_check")])
"""

func _enter_tree() -> void:
	_run.call_deferred()

func _run() -> void:
	if Engine.has_singleton("RAHRegistry"):
		return
	await get_tree().create_timer(1.0).timeout
	while EditorInterface.get_resource_filesystem().is_scanning():
		await get_tree().process_frame
	var file := FileAccess.open(SAVE_CHECK, FileAccess.WRITE)
	file.store_string(SAVE_CHECK_TEXT)
	file.close()
	var script: Resource = load(SAVE_CHECK)
	if script == null or script.get_class() != "OScript" or ResourceSaver.save(script, SAVE_CHECK) != OK:
		push_error("Orchestrator could not save an orchestration.")
		get_tree().quit(1)
		return
	print("Orchestrator compat editor quit")
	get_tree().quit()
