extends Node

signal message(value: String)

func receive(_value: String) -> void:
	pass

func receive_bound(_value: String, _number: int, _label: String, _path: NodePath) -> void:
	pass

func receive_empty() -> void:
	pass
