extends Node

func _ready() -> void:
	# No configuration, token restore, browser, HTTP or gateway connection.
	var client: JoystickClient = JoystickClient.new()
	add_child(client)
	var gateway: JoystickGateway = JoystickGateway.new()
	gateway.auto_reconnect = false
	add_child(gateway)
	if Engine.has_singleton("RAHGameRegistry"):
		if client.register_rah_tools() != OK:
			push_error("Cuedot Joystick game registration failed")
			get_tree().quit(1)
	else:
		print("Cuedot Joystick compat game quit")
		get_tree().quit()
