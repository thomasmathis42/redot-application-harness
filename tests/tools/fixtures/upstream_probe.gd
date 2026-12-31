@tool
extends RefCounted


# Called only in a disposable copy of the adapter fixture. Inspect both the
# original dock parent and the title exposed by a legacy EditorDock wrapper.
static func run(plugin: EditorPlugin, dock: Control) -> void:
	var manifest := ConfigFile.new()
	if manifest.load("res://addons/adapter_fixture/rah_tools.cfg") != OK or manifest.get_value("rah", "api") != 1:
		return
	var methods := {}
	for section in manifest.get_sections():
		if not section.begins_with("tool."):
			continue
		var method: String = manifest.get_value(section, "method")
		for info in plugin.get_method_list():
			if info.name == method:
				methods[method] = [info.args, info["return"], info.default_args, info.flags]
		if not methods.has(method):
			return
	var sample: Dictionary = JSON.parse_string(FileAccess.get_file_as_string("res://sample.json"))
	if sample.rah_api != 1 or sample.op != "stamp_note" or not methods.has(sample.op):
		return
	var parent := dock.get_parent()
	var title := ""
	if parent is TabContainer:
		title = parent.get_tab_title(parent.get_tab_idx_from_control(dock))
	elif parent.is_class("EditorDock"):
		title = parent.get("title")
	var root := "dock:" + title
	for step: Dictionary in sample.steps:
		var target: Dictionary = step.target
		var control := dock.get_node_or_null(NodePath(target.path))
		if target.root != root or control == null or control.get_class() != target["class"]:
			return
		if step.action == "set" and control is LineEdit and step.value == "@arg:note":
			control.text = sample.args.note
		elif step.action == "press" and control is Button:
			control.pressed.emit()
		else:
			return
	var report := FileAccess.open("res://probe.json", FileAccess.WRITE)
	report.store_string(JSON.stringify({"parent": parent.get_class(), "root": root, "methods": methods}))
	plugin.tree_exited.connect(func() -> void: print("RAH upstream fixture quit"))
