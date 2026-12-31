extends Node

func _ready() -> void:
	# Unconfigured client: no API key, OAuth session, native helper or HTTP request.
	var client: YouTubeLiveClient = YouTubeLiveClient.new()
	add_child(client)
	if Engine.has_singleton("RAHGameRegistry"):
		if client.register_rah_tools() != OK:
			push_error("Cuedot YouTube game registration failed")
			get_tree().quit(1)
	else:
		print("Cuedot YouTube compat game quit")
		get_tree().quit()
