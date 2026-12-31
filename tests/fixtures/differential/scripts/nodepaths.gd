@tool
extends Node2D

# Redot 26.3 core/object/object.h: internal PROPERTY_HINT_NO_NODEPATH is not bound.
const NO_NODEPATH_HINT: int = 41

@export var targets: Array[NodePath] = []
@export var mapping: Dictionary = {}
@export var path_resource: Resource
@export var literal_path: NodePath
@export var node_target: Node

func _validate_property(property: Dictionary) -> void:
	if property["name"] == "literal_path":
		property["hint"] = NO_NODEPATH_HINT
