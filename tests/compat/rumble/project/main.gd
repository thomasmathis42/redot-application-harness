extends Node

func _ready() -> void:
	# Unconfigured client: no credential helper, stored API URL, state file or HTTP request.
	var client: RumbleLiveClient = RumbleLiveClient.new()
	add_child(client)
	if Engine.has_singleton("RAHGameRegistry"):
		if client.register_rah_tools() != OK:
			push_error("Cuedot Rumble game registration failed")
			get_tree().quit(1)
	else:
		print("Cuedot Rumble compat game quit")
		get_tree().quit()
