extends Node

func _ready() -> void:
	# No host, join, provider or signaling connection is started.
	var entity: P2PNode = P2PNode.new()
	entity.entity_id = "compat_entity"
	add_child(entity)
	if not Engine.has_singleton("RAHGameRegistry"):
		print("P2P compat game quit")
		get_tree().quit()
