@tool
extends EditorPlugin

var _importer: EditorImportPlugin = preload("res://addons/rah_ct/importer.gd").new()
var _alternate: EditorImportPlugin = preload("res://addons/rah_ct/importer_alt.gd").new()

func _enter_tree() -> void:
	add_import_plugin(_importer)
	add_import_plugin(_alternate)
	add_custom_type("EditorGateThingy", "Node2D", preload("res://addons/rah_ct/thingy.gd"), null)
	add_custom_type("Thingy", "Node2D", preload("res://addons/rah_ct/thingy.gd"), null)

func _exit_tree() -> void:
	remove_import_plugin(_alternate)
	remove_import_plugin(_importer)
	remove_custom_type("EditorGateThingy")
	remove_custom_type("Thingy")
