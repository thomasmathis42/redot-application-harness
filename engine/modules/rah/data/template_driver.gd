# Redot Application Harness (RAH). MIT License. See LICENSE.
# Loaded outside the exported pack only for scripted template runs.
extends SceneTree

# A separate marker for each physics tick, even on multi-tick render frames.
class TickEnd extends Object:
	signal reached

	func _notification(what: int) -> void:
		if what == NOTIFICATION_PREDELETE:
			reached.emit()


var plan: Dictionary
var next_event := 0
var peer: ENetMultiplayerPeer
var deadline: int
var port: int
var started := -1
var tick := 0
var removals := 0


func _initialize() -> void:
	var folder: String = get_script().resource_path.get_base_dir()
	plan = JSON.parse_string(FileAccess.get_file_as_string(folder.path_join("plan.json")))
	if plan.has("exchange") and not _join():
		push_error("Template loopback connection failed")
		quit(1)
		return
	# Match native startup. The main scene and autoloads must enter the tree
	# together, before the first physics or idle callback at any render rate.
	var packed := load(ProjectSettings.get_setting("application/run/main_scene")) as PackedScene
	var scene := packed.instantiate() if packed != null else null
	if scene == null:
		push_error("Template main scene could not be instantiated")
		quit(1)
		return
	root.add_child(scene)
	current_scene = scene
	root.ready.connect(_run, CONNECT_ONE_SHOT)


func _finalize() -> void:
	# SceneTree has deleted the root. Its players scheduled their streams for
	# removal on the next Dummy mix. No scene frames run while we wait for it.
	var stopped := Time.get_ticks_usec()
	while true:
		# Read time first. The driver locks the mix timestamp until that mix ends.
		var elapsed := Time.get_ticks_usec() - stopped
		if elapsed > AudioServer.get_time_since_last_mix() * 1000000.0:
			return
		if elapsed >= 1000000:
			push_warning("Template audio mixer did not advance after scene shutdown")
			return
		OS.delay_msec(2)


# Each export gets a fresh directory. Only the host allocates the port.
# Wait outside the frame loop so setup cannot exhaust --quit-after.
func _join() -> bool:
	deadline = Time.get_ticks_msec() + int(plan.wait_ms)
	var address := "127.0.0.1"
	peer = ENetMultiplayerPeer.new()
	peer.set_bind_ip(address)
	var path: String = plan.exchange.path_join("port")
	if plan.server:
		if peer.create_server(0, int(plan.count) - 1) != OK:
			return false
		port = peer.get_host().get_local_port()
		var file := FileAccess.open(path, FileAccess.WRITE)
		if file == null or port <= 0:
			return false
		file.store_32(port)
		file.close()
	else:
		while Time.get_ticks_msec() < deadline:
			var file := FileAccess.open(path, FileAccess.READ)
			if file != null and file.get_length() == 4:
				port = file.get_32()
				break
			OS.delay_msec(2)
		if port <= 0 or peer.create_client(address, port) != OK:
			return false
	get_multiplayer().multiplayer_peer = peer
	return true


func _ready_group() -> bool:
	var api := get_multiplayer()
	var announced := false
	while Time.get_ticks_msec() < deadline:
		if api.multiplayer_peer != peer or peer.get_connection_status() == MultiplayerPeer.CONNECTION_DISCONNECTED:
			return false
		api.poll()
		if peer.get_connection_status() == MultiplayerPeer.CONNECTION_CONNECTED and api.get_peers().size() == plan.count - 1:
			if not announced:
				var flag := FileAccess.open(plan.exchange.path_join("ready-%d" % plan.index), FileAccess.WRITE)
				if flag == null:
					return false
				flag.close()
				announced = true
			var ready := true
			for i in range(int(plan.count)):
				if not FileAccess.file_exists(plan.exchange.path_join("ready-%d" % i)):
					ready = false
					break
			if ready:
				var peers := api.get_peers()
				peers.sort()
				print(plan.prefix + JSON.stringify({"port": port, "peer_id": api.get_unique_id(), "peers": Array(peers)}))
				return true
		OS.delay_msec(2)
	return false


func _run() -> void:
	if peer != null and not _ready_group():
		push_error("Template loopback membership failed")
		quit(1)
		return
	Input.use_accumulated_input = false
	if not _sample(0):
		quit(1)
		return
	node_removed.connect(func(_node: Node) -> void: removals += 1)
	started = Time.get_ticks_usec()


func _physics_process(_delta: float) -> bool:
	# This hook precedes physics_frame listeners, just like the sandbox's input.
	if started < 0:
		return true
	if peer != null:
		# Fixed FPS otherwise lets a small export finish before its peers can send.
		var delay := started + int(tick * 1000000.0 / plan.hz) - Time.get_ticks_usec()
		if delay > 0:
			OS.delay_usec(delay)
		if (get_multiplayer().multiplayer_peer != peer or peer.get_connection_status() != MultiplayerPeer.CONNECTION_CONNECTED
				or get_multiplayer().get_peers().size() != plan.count - 1):
			push_error("Template loopback connection lost")
			quit(1)
			return true
	while next_event < plan.timeline.size() and plan.timeline[next_event].frame <= tick:
		var item: Dictionary = plan.timeline[next_event]
		if not InputMap.has_action(item.action):
			push_error("Unknown template action " + item.action)
			quit(1)
			return true
		var event := InputEventAction.new()
		event.action = item.action
		event.pressed = item.get("pressed", true)
		event.strength = item.get("strength", 1.0)
		Input.parse_input_event(event)
		Input.flush_buffered_events()
		next_event += 1
	tick += 1
	_finish_tick()
	# SceneTree still runs this tick. Returning true stops the loop afterwards
	# without overwriting an exit code set by the game during its final tick.
	return tick == plan.frames


func _finish_tick() -> void:
	# The first marker runs after physics timers and tweens. Queue the next
	# behind their frees. A node leaving can queue another, so wait for a
	# pass with no further removals in the same deletion flush.
	var seen := -1
	while true:
		var end := TickEnd.new()
		queue_delete(end)
		await end.reached
		if removals == seen:
			break
		seen = removals
	if not _sample(tick):
		quit(1)
		return
	if tick < plan.frames:
		return
	if peer != null:
		for check: Dictionary in plan.checks:
			check.erase("node")
			check.erase("property")
		print(plan.prefix + JSON.stringify({"replication": plan.checks}))
		# A final idle update can follow the last tick. Stop polling before any
		# client disconnects so the host cannot relay teardown to a closing peer.
		set_multiplayer_poll_enabled(false)
		# Keep sockets open until all players have sampled their final frame.
		var done := FileAccess.open(plan.exchange.path_join("done-%d" % plan.index), FileAccess.WRITE)
		if done == null:
			quit(1)
			return
		done.close()
		deadline = Time.get_ticks_msec() + 2000
		for i in range(int(plan.count)):
			while not FileAccess.file_exists(plan.exchange.path_join("done-%d" % i)):
				if Time.get_ticks_msec() >= deadline:
					push_error("Template loopback group did not finish")
					quit(1)
					return
				OS.delay_msec(2)
	print(plan.prefix + "done")


func _sample(frame: int) -> bool:
	var values := {}
	for check: Dictionary in plan.get("checks", []):
		var actual: Variant = _read(check)
		if actual == null:
			return false
		var expected: Variant = check.expected
		var matches := false
		if typeof(actual) == typeof(expected) or (typeof(actual) in [TYPE_INT, TYPE_FLOAT] and typeof(expected) in [TYPE_INT, TYPE_FLOAT]):
			matches = actual == expected
		check.actual = actual
		if frame == 0:
			check.initial = actual
			check.status = "already_matched" if matches else "mismatch"
			check.settled_frame = null
		elif check.status != "already_matched":
			if not matches:
				check.status = "mismatch"
				check.settled_frame = null
			elif check.settled_frame == null:
				check.settled_frame = frame
				check.status = "passed" if frame <= check.by_frame else "late"
	for probe: Dictionary in plan.probes:
		var at: Array = probe.get("at", [])
		var interval := int(probe.get("interval", 0))
		if not (at.has(float(frame)) or (interval > 0 and frame % interval == 0)
				or (not probe.has("at") and frame == plan.frames)):
			continue
		var value: Variant = _read(probe)
		if value == null:
			return false
		values[probe.path] = value
	if not values.is_empty():
		print(plan.prefix + JSON.stringify({"frame": frame, "t": float(frame) / plan.hz, "values": values}))
	return true


func _read(probe: Dictionary) -> Variant:
	var base := root if probe.node.begins_with("/root/") else current_scene
	var node: Node = base.get_node_or_null(probe.node) if base != null else null
	var value: Variant = node.get_indexed(probe.property) if node != null else null
	if typeof(value) not in [TYPE_BOOL, TYPE_INT, TYPE_FLOAT, TYPE_STRING, TYPE_STRING_NAME]:
		push_error("Missing or non-scalar template probe " + probe.path)
		return null
	return str(value) if typeof(value) == TYPE_STRING_NAME else value
