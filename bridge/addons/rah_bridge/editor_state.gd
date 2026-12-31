# Read-only questions about the person's editor (open scenes, script-editor tabs, the
# inspector, the shader editor) and the refresh steps after files were written. Uses only
# APIs stock Redot 26.3 exposes; the RAH build's RAHRegistry helpers are used only when
# present. Anything that cannot be mapped with certainty is reported as unknown so the
# caller can refuse instead of guessing.
extends RefCounted

const SCAN_WAIT_MSEC: int = 20000
const MAX_NODES: int = 500
const MAX_REFERENCE_NODES: int = 20000

var _registry: Object = null
var _live_info: Dictionary = {}
var _tool_pattern: RegEx = RegEx.create_from_string("@tool\\b")
var _declaration_pattern: RegEx = RegEx.create_from_string("^(func|var|const|signal|enum|class|static)\\b")


func _init() -> void:
	if Engine.has_singleton("RAHRegistry"):
		_registry = Engine.get_singleton("RAHRegistry")


func is_rah_build() -> bool:
	return _registry != null


## True when this RAH editor speaks live mode: its host_info reports live_api 1. Stock Redot has no
## registry, so it never does. The answer cannot change while the editor runs, so it is asked once.
func can_live() -> bool:
	if _registry == null or not _registry.has_method("call_tool"):
		return false
	if _live_info.is_empty():
		var reply: Dictionary = _registry.call("call_tool", "host_info", {})
		var info: Variant = reply.get("result")
		_live_info = {"api": 0, "rah_version": "", "patch_series": ""}
		if bool(reply.get("ok", false)) and info is Dictionary:
			_live_info = {
				"api": int(info.get("live_api", 0)),
				"rah_version": str(info.get("rah_version", "")),
				"patch_series": str(info.get("patch_series", "")),
			}
	return int(_live_info["api"]) == 1


## What /v1/hello reports about live mode: the API number and the RAH build, which must match the sandbox's.
func live_info() -> Dictionary:
	if not can_live():
		return {}
	return {"api": 1, "rah_version": _live_info["rah_version"], "patch_series": _live_info["patch_series"]}


## Runs one tool through the registry's live policy. The registry decides everything; the bridge adds nothing.
func live_call(tool: String, arguments: Dictionary) -> Dictionary:
	if not can_live():
		return {"ok": false, "error": "live mode is not available in this editor", "details": {"code": "unsupported", "reason": "stock_editor"}}
	return _registry.call("call_tool", tool, arguments)


## The live tools (core tools whose contexts include live), the open scenes and the current scene's history.
func live_status_info() -> Dictionary:
	var result: Dictionary = {"current_scene": null, "open_scenes": [], "scene_history": null, "tools": []}
	if not can_live():
		return result
	var listing: Dictionary = live_call("scene_list_open", {})
	var scenes: Array = []
	if bool(listing.get("ok", false)) and listing["result"] is Dictionary:
		scenes = listing["result"].get("scenes", [])
	result["open_scenes"] = scenes
	for scene: Variant in scenes:
		if scene is Dictionary and bool(scene.get("current", false)):
			result["current_scene"] = scene.get("path")
	if result["current_scene"] is String and not str(result["current_scene"]).is_empty():
		var history: Dictionary = live_call("editor_history", {"scene": result["current_scene"]})
		if bool(history.get("ok", false)) and history["result"] is Dictionary:
			var data: Dictionary = history["result"]
			result["scene_history"] = {
				"actions": data.get("actions", []), "position": data.get("position", -1), "unsaved": data.get("unsaved", false),
			}
	var tools: Array = []
	for name: String in _registry.call("get_tool_names"):
		var descriptor: Dictionary = _registry.call("get_tool_descriptor", name)
		# An add-on tool carries an add-on id; only core tools can be live, and host_info is the bridge's own question.
		if name != "host_info" and not descriptor.has("addon_id") and "live" in descriptor.get("contexts", []):
			tools.append(name)
	tools.sort()
	result["tools"] = tools
	return result


## True when the editor can say whether an open scene has unsaved edits (RAH build only).
func can_check_scene_unsaved() -> bool:
	return _registry != null and _registry.has_method("is_scene_unsaved")


## Only meaningful when can_check_scene_unsaved() is true.
func is_scene_unsaved(path: String) -> bool:
	if not can_check_scene_unsaved():
		return true
	return bool(_registry.call("is_scene_unsaved", path))


## True when the editor can say whether a cached resource holds unsaved undo actions in
## the global history (RAH build only).
func can_check_resource_unsaved() -> bool:
	return _registry != null and _registry.has_method("is_resource_unsaved")


func is_resource_unsaved(path: String) -> bool:
	if not can_check_resource_unsaved():
		return false
	return bool(_registry.call("is_resource_unsaved", path))


func open_scenes() -> PackedStringArray:
	return EditorInterface.get_open_scenes()


func is_scene_open(path: String) -> bool:
	return path in EditorInterface.get_open_scenes()


# --- Script editor tabs --------------------------------------------------------------------

## Every open script-editor tab (scripts and text files) mapped to its file through the
## editor's own tab list: {"ok": bool, "detail": String, "tabs": [{path, unsaved, editor,
## script}]}. `ok` is false when the mapping is not certain (the tab list is filtered or
## could not be found, or a tab disagrees with its highlighter); callers must then refuse.
## Tabs are never matched by content.
func open_tabs() -> Dictionary:
	var result: Dictionary = {"ok": true, "detail": "", "tabs": []}
	var script_editor: ScriptEditor = EditorInterface.get_script_editor()
	if script_editor == null:
		return _tabs_unknown("the script editor is not available")
	var editors: Array = script_editor.get_open_script_editors()
	if editors.is_empty():
		return result
	var first: Node = editors[0] as Node
	var tab_container: TabContainer = first.get_parent() as TabContainer if first != null else null
	if tab_container == null:
		return _tabs_unknown("the script editor's tab container could not be found")
	var scripts_by_path: Dictionary = {}
	for script: Variant in script_editor.get_open_scripts():
		if script is Script and not (script as Script).resource_path.is_empty():
			scripts_by_path[(script as Script).resource_path] = script
	var wanted: Dictionary = {}
	for editor: Variant in editors:
		var control: Control = editor as Control
		if control == null:
			return _tabs_unknown("an open tab is not a control")
		wanted[tab_container.get_tab_idx_from_control(control)] = editor
	var list: ItemList = _find_tab_list(script_editor, wanted, tab_container)
	if list == null:
		return _tabs_unknown("the script editor's file list could not be read; clear its filter and close text tabs, then try again")
	var tabs: Array = []
	var seen_paths: Dictionary = {}
	for i: int in list.item_count:
		var index: int = int(list.get_item_metadata(i))
		if not wanted.has(index):
			continue  # A help page or another non-file item; it is not a tab the bridge maps.
		var editor: Variant = wanted[index]
		var path: String = list.get_item_tooltip(i)
		var text_edit: TextEdit = _text_edit(editor)
		if text_edit == null:
			return _tabs_unknown("a tab has no text editor")
		if not path.begins_with("res://"):
			continue  # A new file that was never saved; it is not in the project.
		var highlighter: SyntaxHighlighter = text_edit.syntax_highlighter
		if highlighter != null and highlighter.has_method("_get_edited_resource"):
			var edited: Variant = highlighter.call("_get_edited_resource")
			if edited is Resource and not (edited as Resource).resource_path.is_empty() and (edited as Resource).resource_path != path:
				return _tabs_unknown("a tab's file list entry and its editor disagree")
		seen_paths[path] = true
		tabs.append({
			"path": path, "editor": editor, "script": scripts_by_path.get(path),
			"unsaved": text_edit.get_version() != text_edit.get_saved_version(),
		})
	for path: String in scripts_by_path.keys():
		if not seen_paths.has(path):
			return _tabs_unknown("an open script has no entry in the script editor's file list")
	result["tabs"] = tabs
	return result


func _tabs_unknown(detail: String) -> Dictionary:
	return {"ok": false, "detail": detail, "tabs": []}


## The ScriptEditor's file list: the ItemList whose items carry one tab index each (as
## metadata) covering every open script tab exactly once, each with a tooltip (the file
## path, or the editor's "unsaved file" text). Items for tabs that are not script editors
## (help pages; the members and help overviews never set tooltips) are allowed only when
## the tab at that index exists and is not a ScriptEditorBase.
func _find_tab_list(script_editor: ScriptEditor, wanted: Dictionary, tab_container: TabContainer) -> ItemList:
	for candidate: Node in script_editor.find_children("*", "ItemList", true, false):
		var list: ItemList = candidate as ItemList
		if list == null or list.item_count < wanted.size():
			continue
		var indices: Dictionary = {}
		var good: bool = true
		for i: int in list.item_count:
			var meta: Variant = list.get_item_metadata(i)
			if not (meta is int) or indices.has(meta):
				good = false
				break
			indices[meta] = true
			if wanted.has(meta):
				if list.get_item_tooltip(i).is_empty():
					good = false
					break
			else:
				var index: int = meta
				var control: Control = tab_container.get_tab_control(index) if index >= 0 and index < tab_container.get_tab_count() else null
				if control == null or control is ScriptEditorBase:
					good = false
					break
		if not good:
			continue
		for index: Variant in wanted.keys():
			if not indices.has(index):
				good = false
				break
		if good:
			return list
	return null


func _text_edit(editor: Variant) -> TextEdit:
	var base: ScriptEditorBase = editor as ScriptEditorBase
	if base == null:
		return null
	return base.get_base_editor() as TextEdit


## Reloads a clean open script tab from disk right after rechecking that it is still
## clean. Returns "reloaded", "updated" (text replaced but the Script not reloaded, for
## tool and add-on scripts), "stale" (the tab was edited meanwhile; left alone),
## "not_open", "unknown" (tabs could not be mapped) or "missing" (file unreadable).
func reload_tab(path: String, allow_reload: bool) -> String:
	var mapping: Dictionary = open_tabs()
	if not mapping["ok"]:
		return "unknown"
	for tab: Dictionary in mapping["tabs"]:
		if tab["path"] != path:
			continue
		var text_edit: TextEdit = _text_edit(tab["editor"])
		if text_edit == null or tab["unsaved"]:
			return "stale"
		var text: String = FileAccess.get_file_as_string(path)
		if FileAccess.get_open_error() != OK:
			return "missing"
		var script: Script = tab["script"] as Script
		if script != null:
			script.source_code = text
			if allow_reload:
				script.reload(true)
		var line: int = text_edit.get_caret_line()
		var column: int = text_edit.get_caret_column()
		text_edit.text = text
		text_edit.set_caret_line(line)
		text_edit.set_caret_column(column)
		text_edit.tag_saved_version()
		return "reloaded" if (allow_reload or script == null) else "updated"
	return "not_open"


## Refreshes a script that is loaded but not open in the script editor. Tool and add-on
## scripts (allow_reload false) are left to the next editor restart.
func refresh_cached_script(path: String, allow_reload: bool) -> void:
	if not allow_reload or not ResourceLoader.has_cached(path):
		return
	var resource: Resource = ResourceLoader.load(path, "Script", ResourceLoader.CACHE_MODE_REUSE)
	var script: Script = resource as Script
	if script == null:
		return
	var text: String = FileAccess.get_file_as_string(path)
	if FileAccess.get_open_error() != OK:
		return
	script.source_code = text
	script.reload(true)


## True for scripts the bridge must never hot-reload: anything under res://addons/, a
## script whose new text declares @tool, or a cached script that is a tool script.
func is_tool_or_addon_script(path: String, new_text: String) -> bool:
	if path.to_lower().begins_with("res://addons/"):
		return true
	if not new_text.is_empty() and declares_tool(new_text):
		return true
	if ResourceLoader.has_cached(path):
		var script: Script = ResourceLoader.load(path, "Script", ResourceLoader.CACHE_MODE_REUSE) as Script
		if script != null and script.is_tool():
			return true
	return false


## True when the script text carries the @tool annotation anywhere before its first
## top-level func, var, const, signal, enum, class or static declaration, on any line;
## comments are excluded. False positives are acceptable, false negatives are not.
func declares_tool(text: String) -> bool:
	for raw_line: String in text.split("\n"):
		var line: String = raw_line.trim_suffix("\r")
		if _declaration_pattern.search(line) != null:
			return false
		if _tool_pattern.search(_strip_comment(line)) != null:
			return true
	return false


## The line without its trailing comment; `#` inside a string literal does not count.
func _strip_comment(line: String) -> String:
	var quote: String = ""
	var escaped: bool = false
	for i: int in line.length():
		var c: String = line[i]
		if not quote.is_empty():
			if escaped:
				escaped = false
			elif c == "\\":
				escaped = true
			elif c == quote:
				quote = ""
			continue
		if c == "\"" or c == "'":
			quote = c
		elif c == "#":
			return line.substr(0, i)
	return line


# --- Inspector and shader editor -----------------------------------------------------------

## Owner paths of the resources shown in the inspector (the main inspector and any nested
## sub-inspector), as {path: true}.
func inspector_paths() -> Dictionary:
	var paths: Dictionary = {}
	var inspector: EditorInspector = EditorInterface.get_inspector()
	if inspector == null:
		return paths
	var inspectors: Array = [inspector]
	inspectors.append_array(inspector.find_children("*", "EditorInspector", true, false))
	for node: Variant in inspectors:
		var current: EditorInspector = node as EditorInspector
		if current == null:
			continue
		var edited: Object = current.get_edited_object()
		if edited is Resource:
			var path: String = (edited as Resource).resource_path
			if path.begins_with("res://"):
				paths[path.get_slice("::", 0)] = true
	return paths


## Files open in the shader editor (text and visual shader tabs), read from the shader
## editor's own file list: {"ok": bool, "paths": {path: true}}. `ok` is false when a
## shader editor exists but its list could not be read.
func shader_editor_paths() -> Dictionary:
	var result: Dictionary = {"ok": true, "paths": {}}
	var base: Control = EditorInterface.get_base_control()
	if base == null or base.get_tree() == null:
		return result
	var root: Node = base.get_tree().root
	var editors: Array[Node] = root.find_children("*", "TextShaderEditor", true, false)
	editors.append_array(root.find_children("*", "VisualShaderEditor", true, false))
	var seen: Dictionary = {}
	for editor: Node in editors:
		var tabs: TabContainer = editor.get_parent() as TabContainer
		if tabs == null or seen.has(tabs):
			continue
		seen[tabs] = true
		var list: ItemList = null
		var column: Node = tabs.get_parent()
		var split: Node = column.get_parent() if column != null else null
		if split != null:
			for child: Node in split.get_children():
				if child is ItemList:
					list = child
		if list == null or list.item_count != tabs.get_tab_count():
			result["ok"] = false
			continue
		for i: int in list.item_count:
			var tip: String = list.get_item_tooltip(i)
			if tip.begins_with("res://"):
				result["paths"][tip.get_slice("::", 0)] = true
	return result


# --- Scenes -------------------------------------------------------------------------------

## Reloads an open scene in place. The caller rechecks that it is clean first.
func reload_scene(path: String) -> void:
	if is_scene_open(path):
		EditorInterface.reload_scene_from_path(path)


## Direct dependencies of a resource file as res:// paths and uid:// texts.
func dependencies(path: String) -> PackedStringArray:
	var result: PackedStringArray = PackedStringArray()
	if not ResourceLoader.exists(path):
		return result
	for dep: String in ResourceLoader.get_dependencies(path):
		for segment: String in dep.split("::"):
			if segment.begins_with("uid://"):
				result.append(segment)
				var id: int = ResourceUID.text_to_id(segment)
				if ResourceUID.has_id(id):
					result.append(ResourceUID.get_id_path(id))
			elif segment.begins_with("res://"):
				result.append(segment)
	return result


## Describes an open scene for test hooks: node type, editor_description and text.
func describe_scene(path: String) -> Dictionary:
	var properties: Dictionary = {}
	for root: Node in EditorInterface.get_open_scene_roots():
		if root.scene_file_path != path:
			continue
		var pending: Array[Node] = [root]
		while not pending.is_empty() and properties.size() < MAX_NODES:
			var node: Node = pending.pop_front()
			var info: Dictionary = {"type": node.get_class(), "editor_description": node.editor_description}
			var text: Variant = node.get("text")
			if text != null:
				info["text"] = text
			properties[str(root.get_path_to(node))] = info
			for child: Node in node.get_children():
				pending.append(child)
		break
	return properties


## What every open scene references right now, saved or not: the saved scene's dependency
## list (res:// paths and uid:// texts), the scene files its nodes instance and the files of
## the resources its node properties hold. {scene path: {reference: true}}.
func open_scene_references() -> Dictionary:
	var result: Dictionary = {}
	for root: Node in EditorInterface.get_open_scene_roots():
		if root == null:
			continue
		var references: Dictionary = {}
		if not root.scene_file_path.is_empty():
			for dep: String in dependencies(root.scene_file_path):
				references[dep] = true
		var resources_seen: Dictionary = {}
		var budget: Array = [MAX_REFERENCE_NODES]
		var pending: Array[Node] = [root]
		var visited: int = 0
		while not pending.is_empty() and visited < MAX_REFERENCE_NODES:
			var node: Node = pending.pop_back()
			visited += 1
			if node != root and not node.scene_file_path.is_empty():
				references[node.scene_file_path] = true
			for info: Dictionary in node.get_property_list():
				if (int(info.get("usage", 0)) & PROPERTY_USAGE_STORAGE) != 0:
					_collect_references(node.get(str(info["name"])), references, resources_seen, budget)
			for child: Node in node.get_children():
				pending.append(child)
		if not pending.is_empty():
			references["*"] = true
		result[root.scene_file_path if not root.scene_file_path.is_empty() else "res://::unsaved-scene-%d" % root.get_instance_id()] = references
	return result


## Follow embedded resources and arrays too: unsaved materials and script arrays need
## not occur in the saved scene dependency list. Exhaustion fails closed at the caller.
func _collect_references(value: Variant, references: Dictionary, seen: Dictionary, budget: Array, depth: int = 0) -> void:
	if budget[0] <= 0 or depth >= 64:
		references["*"] = true
		return
	budget[0] -= 1
	if value is Resource:
		if seen.has(value):
			return
		seen[value] = true
		var path: String = value.resource_path
		if path.begins_with("res://"):
			references[path.get_slice("::", 0)] = true
		for info: Dictionary in value.get_property_list():
			if (int(info.get("usage", 0)) & PROPERTY_USAGE_STORAGE) != 0:
				_collect_references(value.get(str(info["name"])), references, seen, budget, depth + 1)
	elif value is Array:
		for item: Variant in value:
			_collect_references(item, references, seen, budget, depth + 1)
	elif value is Dictionary:
		for key: Variant in value:
			_collect_references(key, references, seen, budget, depth + 1)
			_collect_references(value[key], references, seen, budget, depth + 1)


## Makes a real undoable edit on an open scene's root (test hooks) so the editor counts
## the scene as unsaved. Returns false when the scene is not open.
func make_test_scene_edit(path: String) -> bool:
	if not is_scene_open(path):
		return false
	EditorInterface.open_scene_from_path(path)
	var root: Node = EditorInterface.get_edited_scene_root()
	if root == null or root.scene_file_path != path:
		return false
	var undo_redo: EditorUndoRedoManager = EditorInterface.get_editor_undo_redo()
	undo_redo.create_action("RAH bridge test edit", UndoRedo.MERGE_DISABLE, root)
	undo_redo.add_do_property(root, "editor_description", "RAH bridge test edit %d" % Time.get_ticks_msec())
	undo_redo.add_undo_property(root, "editor_description", root.editor_description)
	undo_redo.commit_action()
	return true


## Tells the editor's file system about written, moved and removed files, reimports
## assets whose source or .import changed, and starts a change scan. Call poll() each
## frame until it returns true (scan done or the wait expired).
class Refresh:
	extends RefCounted
	var _fs: EditorFileSystem
	var _deadline: int = 0
	var timed_out: bool = false

	func _init(touched: PackedStringArray, reimport: PackedStringArray) -> void:
		_fs = EditorInterface.get_resource_filesystem()
		for path: String in touched:
			# As in the sandbox, indexing the settings file would add it to all-resources exports.
			if path == "res://project.godot":
				continue
			_fs.update_file(path)
		var known: PackedStringArray = PackedStringArray()
		for path: String in reimport:
			if FileAccess.file_exists(path) and FileAccess.file_exists(path + ".import") and not _fs.get_file_type(path).is_empty():
				# A recognized text/resource type need not have an importer. Keep/skip
				# sidecars also explicitly ask the editor not to import the source.
				var config: ConfigFile = ConfigFile.new()
				if config.load(path + ".import") == OK:
					var importer: String = str(config.get_value("remap", "importer", ""))
					if not importer.is_empty() and importer != "keep" and importer != "skip":
						known.append(path)
		if not known.is_empty():
			_fs.reimport_files(known)
		_fs.scan_sources()
		_deadline = Time.get_ticks_msec() + SCAN_WAIT_MSEC

	func poll() -> bool:
		if not _fs.is_scanning():
			return true
		if Time.get_ticks_msec() > _deadline:
			timed_out = true
			return true
		return false
