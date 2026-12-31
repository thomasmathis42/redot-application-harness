extends Node

## "" while playing, then "win" or "loss". Set once.
var result: String = ""
var frames: int = 0
## Scripted autoplay, used by the release-parity gate: hold move_right from the first
## physics frame, print the outcome and quit with an exit code. Off unless the user
## argument --rah-autoplay is given after -- (exported games) or the game tool
## playtest_autoplay is called (playtests). Other runs are unaffected.
var autoplay: bool = false
## --rah-hang (after --) slows every physics frame, so the parity gate can force a timeout.
var hang: bool = false
## --rah-nonce=<value> logs the value once, so the parity gate can tell a fresh log from a stale one.
## --rah-args logs the user arguments as comma separated UTF-8 hex (argument quoting round trip).
## --rah-spam writes more than 100 MB of log before the first frame (bounded log reads).
const SPAM_LINES := 27500
const SPAM_WIDTH := 4000
## Environment names the parity gate expects the exported game not to inherit from the sandbox.
const SANDBOX_ENVIRONMENT := ["RAH_PORT", "RAH_TOKEN", "RAH_SESSION", "RAH_STATE_DIR", "RAH_DENY", "RAH_PARITY_PROBE"]

const EXIT_CODES := {"win": 10, "loss": 11}


func _ready() -> void:
	print("RAH_FIXTURE_START")
	if Engine.has_singleton("RAHGameRegistry"):
		var registry: Object = Engine.get_singleton("RAHGameRegistry")
		registry.call("register_game_tool", {
			"name": "playtest_state",
			"description": "Read the fixture frame and held input before the physics step.",
		}, _game_state)
		registry.call("register_game_tool", {
			"name": "playtest_autoplay",
			"description": "Start the fixture's scripted autoplay, as the --rah-autoplay user argument does.",
		}, _autoplay_tool)
		registry.call("register_game_tool", {
			"name": "playtest_tone",
			"description": "Play one quarter second of a 440 Hz sine wave.",
		}, _tone_tool)
	var user_args := OS.get_cmdline_user_args()
	hang = "--rah-hang" in user_args
	for argument in user_args:
		if argument.begins_with("--rah-nonce="):
			print("RAH_FIXTURE_NONCE %s" % argument.trim_prefix("--rah-nonce="))
	if "--rah-args" in user_args:
		# Hex, so no backslash or quote has to survive the log on its own.
		var encoded := PackedStringArray()
		for argument in user_args:
			encoded.append(argument.to_utf8_buffer().hex_encode())
		print("RAH_FIXTURE_ARGS %s" % ",".join(encoded))
	if "--rah-spam" in user_args:
		var line := "S".repeat(SPAM_WIDTH)
		for _i in SPAM_LINES:
			print(line)
	if "--rah-autoplay" in user_args:
		start_autoplay()


func start_autoplay() -> void:
	if autoplay:
		return
	autoplay = true
	print("RAH_FIXTURE_AUTOPLAY rah_classes=%s" % ClassDB.class_exists("RAHGame"))
	var leaked := false
	for variable in SANDBOX_ENVIRONMENT:
		leaked = leaked or not OS.get_environment(variable).is_empty()
	print("RAH_FIXTURE_ENV leaked=%s" % leaked)


func _autoplay_tool(_args: Dictionary) -> Dictionary:
	start_autoplay()
	return {"autoplay": autoplay}


func _tone_tool(_args: Dictionary) -> Dictionary:
	var clip := AudioStreamWAV.new()
	clip.format = AudioStreamWAV.FORMAT_16_BITS
	clip.mix_rate = 22000
	var samples := PackedByteArray()
	samples.resize(5500 * 2)
	for i in 5500:
		samples.encode_s16(i * 2, roundi(12000.0 * sin(TAU * 440.0 * i / clip.mix_rate)))
	clip.data = samples
	var player := AudioStreamPlayer.new()
	add_child(player)
	player.stream = clip
	player.finished.connect(player.queue_free)
	player.play()
	return {"hz": 440}


func _game_state(_args: Dictionary) -> Dictionary:
	return {"frames": frames, "pressed": Input.is_action_pressed("move_right")}


func _physics_process(_delta: float) -> void:
	if hang:
		OS.delay_msec(50)
	frames += 1
	if frames == 1:
		print("RAH_FIXTURE_PHYSICS 1")
		if autoplay:
			Input.action_press("move_right")


func finish(outcome: String) -> void:
	if result.is_empty():
		result = outcome
		if autoplay:
			print("RAH_FIXTURE_OUTCOME %s frame=%d" % [outcome, frames])
			get_tree().quit(EXIT_CODES.get(outcome, 1))
