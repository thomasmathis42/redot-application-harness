@tool
extends EditorImportPlugin

func _get_importer_name() -> String:
	return "rah.fixture"

func _get_visible_name() -> String:
	return "Harness Data"

func _get_recognized_extensions() -> PackedStringArray:
	return PackedStringArray(["rahdata"])

func _get_save_extension() -> String:
	return "tres"

func _get_resource_type() -> String:
	return "Resource"

func _get_priority() -> float:
	return 2.0

func _get_preset_count() -> int:
	return 1

func _get_preset_name(_preset_index: int) -> String:
	return "Default"

func _get_import_options(_path: String, _preset_index: int) -> Array[Dictionary]:
	return [
		{"name": "title", "default_value": "imported"},
		{"name": "count", "default_value": 4},
		{"name": "fail", "default_value": false},
	]

func _get_option_visibility(_path: String, _option_name: StringName, _options: Dictionary) -> bool:
	return true

func _import(source_file: String, save_path: String, options: Dictionary, _platform_variants: Array[String], _gen_files: Array[String]) -> Error:
	if options["fail"]:
		return ERR_INVALID_DATA
	var data: Resource = preload("res://addons/rah_ct/data.gd").new()
	data.title = options["title"] + ":" + FileAccess.get_file_as_string(source_file).strip_edges()
	data.tune_count = options["count"]
	return ResourceSaver.save(data, save_path + ".tres")
