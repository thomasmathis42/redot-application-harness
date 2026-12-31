extends Node

func _ready() -> void:
	# Unconfigured client: no relay, broker session, credential helper or HTTP request.
	var client: KickClient = KickClient.new()
	add_child(client)
	if Engine.has_singleton("RAHGameRegistry"):
		if client.register_rah_tools() != OK:
			push_error("Cuedot Kick game registration failed")
			get_tree().quit(1)
	else:
		print("Cuedot Kick compat game quit")
		get_tree().quit()
