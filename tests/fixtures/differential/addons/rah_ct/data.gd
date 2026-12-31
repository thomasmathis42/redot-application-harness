@tool
class_name RAHFixtureData
extends Resource

@export_category("Harness Data")
@export var title: String = "original"
@export var child: RAHFixtureData
@export_group("Tuning", "tune_")
@export var tune_count: int = 3
@export_subgroup("Fine", "tune_fine_")
@export var tune_fine_gain: float = 1.5
@export_group("")
@export var enabled: bool = true
var _score: int = 5

func _get_property_list() -> Array[Dictionary]:
	return [
		{"name": "Dynamic", "type": TYPE_NIL, "usage": PROPERTY_USAGE_GROUP},
		{"name": "dynamic_score", "type": TYPE_INT, "usage": PROPERTY_USAGE_DEFAULT},
		{"name": "locked_score", "type": TYPE_INT, "usage": PROPERTY_USAGE_EDITOR | PROPERTY_USAGE_READ_ONLY},
		{"name": "hidden_score", "type": TYPE_INT, "usage": PROPERTY_USAGE_STORAGE},
	]

func _get(property: StringName) -> Variant:
	if property == &"dynamic_score" or property == &"hidden_score":
		return _score
	if property == &"locked_score":
		return 7
	return null

func _set(property: StringName, value: Variant) -> bool:
	if property == &"dynamic_score" or property == &"hidden_score":
		_score = value
		return true
	return false

func _property_can_revert(property: StringName) -> bool:
	return property == &"dynamic_score"

func _property_get_revert(property: StringName) -> Variant:
	return 5 if property == &"dynamic_score" else null
