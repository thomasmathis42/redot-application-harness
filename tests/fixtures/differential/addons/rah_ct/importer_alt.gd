@tool
extends "res://addons/rah_ct/importer.gd"

func _get_importer_name() -> String:
	return "rah.fixture.alt"

func _get_visible_name() -> String:
	return "Harness Data Alternate"

func _get_priority() -> float:
	return 1.0
