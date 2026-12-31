extends Node

func _ready() -> void:
	# No OAuth, token restore, EventSub, IRC or API request is started.
	var service: TwitchService = TwitchService.new()
	add_child(service)
	var command: TwitchCommand = TwitchCommand.new()
	command.command = "lurk"
	command.aliases.append("hide")
	command.description = "Lurk quietly"
	add_child(command)
	if Engine.has_singleton("RAHGameRegistry"):
		if service.register_rah_tools() != OK:
			push_error("Twitcher game registration failed")
			get_tree().quit(1)
	else:
		print("Twitcher compat game quit")
		get_tree().quit()
