extends SceneTree
## Stock-reader oracle. Copy into a temporary project's .rah_dump/ with .gdignore.
## --headless --path <copy> --audio-driver Dummy --script res://.rah_dump/rah_scene_dump.gd
## -- --output res://.rah_dump/dump.json res://plain.tscn [res://other.tscn ...]

var _failed: bool = false
var _scene_root: Node
var _unsafe_path: RegEx = RegEx.new()


func _initialize() -> void:
	_unsafe_path.compile("(?i)(?<![\\w])[a-z]:[\\\\/]|\\\\\\\\[^\\s]|(?:^|[\\s\"'])/(?!/)\\S")
	var arguments: PackedStringArray = OS.get_cmdline_user_args()
	var output: String = ""
	var paths: PackedStringArray = []
	var index: int = 0
	while index < arguments.size():
		if arguments[index] == "--output" and index + 1 < arguments.size() and output.is_empty():
			index += 1
			output = arguments[index]
		else:
			paths.append(arguments[index])
		index += 1
	if paths.is_empty() or (not output.is_empty() and not _is_project_path(output)):
		_fail("usage: -- [--output res://dump.json] res://scene.tscn [...]")
		quit(2)
		return
	paths.sort()
	var documents: Dictionary = {}
	for path: String in paths:
		if not _is_project_path(path) or documents.has(path) or path == output:
			_fail("input paths must be distinct res:// files and separate from output")
			break
		var resource: Resource = ResourceLoader.load(path, "", ResourceLoader.CACHE_MODE_IGNORE)
		if resource == null:
			_fail("resource load failed")
			break
		if resource is PackedScene:
			documents[path] = _dump_scene(resource as PackedScene)
		else:
			documents[path] = _resource_content(resource, [])
		documents[path]["uid"] = _uid(path)
		documents[path]["ext_resources"] = _ext_resources(path)
	var document: Dictionary = {"schema_version": 1, "files": documents}
	var text: String = JSON.stringify(document, "", true, true)
	if _failed:
		quit(1)
		return
	if output.is_empty():
		print(text)
	else:
		var file: FileAccess = FileAccess.open(output, FileAccess.WRITE)
		if file == null:
			_fail("cannot open dump output")
		else:
			file.store_string(text + "\n")
			file.flush()
			if file.get_error() != OK:
				_fail("cannot write dump output")
			file.close()
	quit(1 if _failed else 0)


func _uid(path: String) -> Variant:
	var uid: int = ResourceLoader.get_resource_uid(path)
	return ResourceUID.id_to_text(uid) if uid != ResourceUID.INVALID_ID else null


func _ext_resources(path: String) -> Array:
	var result: Array = []
	if not path.ends_with(".tscn") and not path.ends_with(".tres") and not path.ends_with(".escn"):
		return result
	var header: RegEx = RegEx.new()
	header.compile("(?m)^\\[ext_resource [^\\n]*\\]")
	var attribute: RegEx = RegEx.new()
	attribute.compile('(path|uid|id)="([^"]*)"')
	for match_header: RegExMatch in header.search_all(FileAccess.get_file_as_string(path)):
		var entry: Dictionary = {"uid": null}
		for match_attribute: RegExMatch in attribute.search_all(match_header.get_string()):
			entry[match_attribute.get_string(1)] = _safe_text(match_attribute.get_string(2))
		if not _is_project_path(entry.get("path", "")):
			_fail("external resource must have a res:// path")
			return []
		entry["resource_uid"] = _uid(entry["path"])
		result.append(entry)
	return result


func _fail(message: String) -> void:
	_failed = true
	printerr("scene dump: " + message)


func _is_project_path(path: String) -> bool:
	if not path.begins_with("res://") or path.contains("\\") or path.contains("::"):
		return false
	for part: String in path.trim_prefix("res://").split("/"):
		if part in ["", ".", ".."] or part.contains(":"):
			return false
	return _unsafe_path.search(path) == null


func _safe_text(value: String) -> String:
	if _unsafe_path.search(value) != null:
		_fail("non-project filesystem path in saved data")
		return ""
	return value


func _dump_scene(scene: PackedScene) -> Dictionary:
	# Do not enter the tree: _ready, Container layout and animation playback must not
	# change saved data. Edit state preserves ownership and editable-instance flags.
	_scene_root = scene.instantiate(PackedScene.GEN_EDIT_STATE_MAIN)
	if _scene_root == null:
		_fail("scene instantiation failed")
		return {}
	var tree: Array = []
	_walk_tree(_scene_root, tree)
	var state: SceneState = scene.get_state()
	var bundled: Dictionary = scene.get("_bundled")
	var deferred: Array = _deferred_properties(bundled)
	var nodes: Array = []
	for index: int in range(state.get_node_count()):
		var properties: Dictionary = {}
		for property_index: int in range(state.get_node_property_count(index)):
			var property: String = state.get_node_property_name(index, property_index)
			properties[_safe_text(property)] = _encode(state.get_node_property_value(index, property_index), [])
		var groups: PackedStringArray = state.get_node_groups(index)
		groups.sort()
		var instance: PackedScene = state.get_node_instance(index)
		nodes.append({
			"path": _safe_text(str(state.get_node_path(index))),
			"name": _safe_text(str(state.get_node_name(index))),
			"type": str(state.get_node_type(index)),
			"owner_path": _safe_text(str(state.get_node_owner_path(index))),
			"index": state.get_node_index(index),
			"instance": _external_path(instance) if instance != null else null,
			"instance_placeholder": _safe_text(state.get_node_instance_placeholder(index)),
			"groups": _safe_strings(groups),
			"properties": properties,
			"deferred_nodepath_properties": deferred[index] if index < deferred.size() else [],
		})
	var connections: Array = []
	for index: int in range(state.get_connection_count()):
		var binds: Array = []
		for value: Variant in state.get_connection_binds(index):
			binds.append(_encode(value, []))
		connections.append({
			"source": _safe_text(str(state.get_connection_source(index))),
			"signal": _safe_text(str(state.get_connection_signal(index))),
			"target": _safe_text(str(state.get_connection_target(index))),
			"method": _safe_text(str(state.get_connection_method(index))),
			"flags": state.get_connection_flags(index),
			"unbinds": state.get_connection_unbinds(index),
			"binds": binds,
		})
	var editable: PackedStringArray = []
	for path: NodePath in bundled.get("editable_instances", []):
		editable.append(_safe_text(str(path)))
	editable.sort()
	_scene_root.free()
	_scene_root = null
	return {"nodes": nodes, "tree": tree, "connections": connections, "editable_instances": editable}


func _walk_tree(node: Node, result: Array) -> void:
	var groups: Array[StringName] = node.get_groups()
	groups.sort()
	result.append({
		"path": _safe_text(str(_scene_root.get_path_to(node))),
		"name": _safe_text(str(node.name)),
		"type": node.get_class(),
		"owner_path": _safe_text(str(_scene_root.get_path_to(node.owner))) if node.owner != null else "",
		"index": node.get_index(),
		"unique_name_in_owner": node.unique_name_in_owner,
		"groups": _safe_strings(groups),
		"editable_instance": node != _scene_root and _scene_root.is_editable_instance(node),
	})
	for child: Node in node.get_children():
		_walk_tree(child, result)


func _safe_strings(values: Variant) -> Array:
	var result: Array = []
	for value: Variant in values:
		result.append(_safe_text(str(value)))
	return result


func _deferred_properties(bundled: Dictionary) -> Array:
	# 26.3 has no GDScript binding for SceneState's deferred-property getter.
	# PackedScene's version-3 bundled storage exposes the flag on property-name IDs.
	if bundled.get("version", 0) != 3:
		_fail("unsupported PackedScene bundled version")
		return []
	var data: PackedInt32Array = bundled["nodes"]
	var names: PackedStringArray = bundled["names"]
	var cursor: int = 0
	var result: Array = []
	for _index: int in range(bundled["node_count"]):
		cursor += 5 # parent, owner, type, name/index, instance
		var count: int = data[cursor]
		cursor += 1
		var properties: PackedStringArray = []
		for _property: int in range(count):
			var name_id: int = data[cursor]
			if name_id & (1 << 30):
				properties.append(_safe_text(names[name_id & ((1 << 30) - 1)]))
			cursor += 2 # name and value
		cursor += 1 + data[cursor] # group count and IDs
		properties.sort()
		result.append(properties)
	return result


func _external_path(resource: Resource) -> String:
	if not _is_project_path(resource.resource_path):
		_fail("external resource must have a res:// path")
		return ""
	return resource.resource_path


func _encode(value: Variant, ancestors: Array) -> Variant:
	# A null Object Variant still has TYPE_OBJECT; var_to_str would log an error.
	if value == null:
		return "null"
	if ancestors.size() > 64:
		_fail("resource nesting exceeds dump limit")
		return null
	if value is Resource:
		var resource: Resource = value
		if not resource.resource_path.is_empty() and not resource.resource_path.contains("::"):
			return {"ext": _external_path(resource)}
		return _resource_content(resource, ancestors)
	if value is Node:
		if _scene_root == null or (value != _scene_root and not _scene_root.is_ancestor_of(value)):
			_fail("node reference outside the saved scene")
			return null
		return {"node": _safe_text(str(_scene_root.get_path_to(value)))}
	if value is Object or typeof(value) in [TYPE_CALLABLE, TYPE_SIGNAL, TYPE_RID]:
		_fail("unsupported object value in saved data")
		return null
	if value is Array:
		var items: Array = []
		for item: Variant in value:
			items.append(_encode(item, ancestors))
		return {"array": items, "element_type": value.get_typed_builtin(),
			"element_class": str(value.get_typed_class_name()),
			"element_script": _encode(value.get_typed_script(), ancestors)}
	if value is Dictionary:
		var entries: Array = []
		for key: Variant in value:
			entries.append([_encode(key, ancestors), _encode(value[key], ancestors)])
		entries.sort_custom(func(a: Array, b: Array) -> bool: return JSON.stringify(a[0], "", true, true) < JSON.stringify(b[0], "", true, true))
		return {"dictionary": entries,
			"key_type": value.get_typed_key_builtin(),
			"key_class": str(value.get_typed_key_class_name()),
			"key_script": _encode(value.get_typed_key_script(), ancestors),
			"value_type": value.get_typed_value_builtin(),
			"value_class": str(value.get_typed_value_class_name()),
			"value_script": _encode(value.get_typed_value_script(), ancestors)}
	return _safe_text(var_to_str(value))


func _resource_content(resource: Resource, ancestors: Array) -> Dictionary:
	if resource in ancestors:
		return {"cycle": ancestors.find(resource), "type": resource.get_class()}
	var chain: Array = ancestors.duplicate()
	chain.append(resource)
	var properties: Dictionary = {}
	var names: PackedStringArray = []
	for info: Dictionary in resource.get_property_list():
		if int(info["usage"]) & PROPERTY_USAGE_STORAGE and info["name"] not in ["resource_path", "resource_scene_unique_id"]:
			names.append(info["name"])
	names.sort()
	for property: String in names:
		properties[_safe_text(property)] = _encode(resource.get(property), chain)
	var result: Dictionary = {"sub": resource.get_class(), "properties": properties}
	if resource is Animation:
		var tracks: Array = []
		for index: int in range(resource.get_track_count()):
			tracks.append({"type": resource.track_get_type(index), "path": _safe_text(str(resource.track_get_path(index)))})
		result["animation_tracks"] = tracks
	return result
