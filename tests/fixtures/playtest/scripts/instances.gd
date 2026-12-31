extends Node

var label: String = OS.get_environment("RAH_INSTANCE")
var isolated: bool = true
var markers: PackedStringArray = []
var server_on_entry: bool
var score: int = 0
var scorer: int = 0
var requested: bool = false
var departures: int = 0
var losses: int = 0
var own_id: int:
	get:
		if multiplayer.multiplayer_peer.get_connection_status() != MultiplayerPeer.CONNECTION_CONNECTED:
			return 0
		return multiplayer.get_unique_id()
var peer_count: int:
	get:
		return multiplayer.get_peers().size()


func _ready() -> void:
	server_on_entry = multiplayer.is_server()
	if server_on_entry:
		multiplayer.peer_connected.connect(_peer_joined)
		multiplayer.peer_disconnected.connect(_peer_left)
	else:
		multiplayer.server_disconnected.connect(_lost_server)
	if label == "replace_peer":
		multiplayer.multiplayer_peer = OfflineMultiplayerPeer.new()
	if label == "slow_host":
		OS.delay_msec(2500)
	var folders := ["user://", OS.get_environment("TEMP")]
	if OS.has_feature("editor"):
		folders.append("res://")
		isolated = not label.is_empty()
	else:
		isolated = label.is_empty() and not ClassDB.class_exists("RAHGame")
		label = str(OS.get_process_id())
	print("MEMBER_" + label)
	isolated = isolated and not OS.has_environment("RAH_TOKEN")
	for folder in folders:
		var path: String = folder.path_join("member.txt")
		markers.append(path)
		if FileAccess.file_exists(path):
			isolated = false
		var file := FileAccess.open(path, FileAccess.WRITE)
		if file == null:
			isolated = false
			return
		file.store_string(label)
		file.close()


func _physics_process(_delta: float) -> void:
	if not server_on_entry and not requested and own_id > 1 and Input.is_action_pressed(&"move_right"):
		requested = true
		_request_point.rpc_id(1)
	for path in markers:
		if FileAccess.get_file_as_string(path) != label:
			isolated = false
	if label == "early_exit":
		get_tree().quit(7)


func _peer_joined(id: int) -> void:
	if scorer > 1 and label != "no_sync":
		_share_score.rpc_id(id, score, scorer)


func _peer_left(_id: int) -> void:
	departures += 1


func _lost_server() -> void:
	losses += 1


@rpc("any_peer", "call_remote", "reliable")
func _request_point() -> void:
	var sender := multiplayer.get_remote_sender_id()
	if multiplayer.is_server() and sender > 1 and sender in multiplayer.get_peers():
		_share_score.rpc(score + 1, sender)


@rpc("authority", "call_local", "reliable")
func _share_score(points: int, sender: int) -> void:
	score = points + 1 if label == "divergent" else points
	scorer = sender
