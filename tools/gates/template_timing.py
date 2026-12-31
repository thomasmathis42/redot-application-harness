"""Check scripted template startup, input and completed physics ticks against the sandbox."""
from __future__ import annotations

import math

from .addons import addons_call, addons_require

PRESET = "Windows Desktop"
SCENE = "res://template_timing.tscn"
SCRIPT = "res://template_timing.gd"
MAIN_KEY = "application/run/main_scene"
RATE_KEY = "physics/common/physics_ticks_per_second"
RATES = ((60, 60), (60, 30), (60, 120), (30, 30))
SECONDS = 0.5
# (frame, action, pressed), in timeline order. Both actions belong to the fixture project.
EVENTS = ((0, "move_right", True), (3, "move_left", True), (6, "move_right", False), (11, "move_left", False))

SOURCE = """extends Node2D

var prepared: bool = false
var hz: int = 0
var ticks: int = 0
var clock_usec: int = 0
var idle_ticks: int = 0
var ready_deferred: bool = false
var mirror: int = 0
var timer_fired: bool = false
var tween_fired: bool = false
var removed: int = 0
var before_tick: bool = false
var idle_down: int = -1
var idle_up: int = -1
var inputs: String = ""
var right_held: int = 0
var right_down: int = -1
var right_up: int = -1
var left_held: int = 0
var left_down: int = -1
var left_up: int = -1


func _ready() -> void:
	hz = Engine.physics_ticks_per_second
	prepared = true
	set_deferred("ready_deferred", true)
	get_tree().physics_frame.connect(_before_tick)


func _before_tick() -> void:
	before_tick = Input.is_action_pressed(&"move_right")


func _process(_delta: float) -> void:
	if Input.is_action_just_pressed(&"move_left"):
		idle_down = idle_ticks
	if Input.is_action_just_released(&"move_left"):
		idle_up = idle_ticks
	idle_ticks += 1


func _input(event: InputEvent) -> void:
	var action := event as InputEventAction
	if action != null:
		inputs += "%d%s%s;" % [ticks, "+" if action.pressed else "-", action.action]


func _temporary() -> Node:
	var transient := Node.new()
	add_child(transient)
	transient.tree_exited.connect(func() -> void: removed += 1)
	return transient


func _physics_process(delta: float) -> void:
	ticks += 1
	clock_usec += roundi(delta * 1000000.0)
	position.x = ticks * 4.0
	set_deferred("mirror", ticks)
	if ticks == 3:
		var first := _temporary()
		var current := first
		for _step in 4:
			var following := _temporary()
			current.tree_exited.connect(following.queue_free)
			current = following
		first.queue_free()
		_temporary().queue_free()
		_temporary().queue_free.call_deferred()
		var timer := get_tree().create_timer(0.0, true, true)
		timer.timeout.connect(func() -> void: timer_fired = true)
		timer.timeout.connect(_temporary().queue_free)
		var tween := create_tween().set_process_mode(Tween.TWEEN_PROCESS_PHYSICS)
		tween.tween_callback(func() -> void: tween_fired = true)
		tween.parallel().tween_callback(_temporary().queue_free)
		if "--timing-quit" in OS.get_cmdline_user_args():
			get_tree().quit(17 if "--nonzero" in OS.get_cmdline_user_args() else 0)
	if Input.is_action_pressed(&"move_right"):
		right_held += 1
	if Input.is_action_just_pressed(&"move_right"):
		right_down = ticks
	if Input.is_action_just_released(&"move_right"):
		right_up = ticks
	if Input.is_action_pressed(&"move_left"):
		left_held += 1
	if Input.is_action_just_pressed(&"move_left"):
		left_down = ticks
	if Input.is_action_just_released(&"move_left"):
		left_up = ticks


func _exit_tree() -> void:
	print("TIMING_EXIT ", ticks)
"""


def _expected(frame: int, hz: int, fps: int) -> dict:
    """Probe values after exactly `frame` ticks, with only earlier frames' input delivered."""
    def span(action: str) -> tuple[int, int]:
        return tuple(at for at, name, _ in EVENTS if name == action)

    idle = max(0, math.ceil((frame - 1) * fps / hz))
    values = {".:prepared": True, ".:hz": hz, ".:ticks": frame, ".:clock_usec": frame * round(1000000 / hz),
              ".:position:x": frame * 4, "/root/GameState:frames": frame,
              ".:idle_ticks": idle,
              ".:ready_deferred": frame > 0, ".:mirror": frame,
              ".:timer_fired": frame >= 3, ".:tween_fired": frame >= 3, ".:removed": 9 if frame >= 3 else 0,
              ".:before_tick": 0 < frame <= 6,
              ".:inputs": "".join(f"{at}{'+' if pressed else '-'}{name};" for at, name, pressed in EVENTS if at < frame)}
    for side in ("right", "left"):
        down, up = span("move_" + side)
        # Holding is immediate. Redot stamps the edge for the next physics tick.
        values[f".:{side}_held"] = max(0, min(frame, up) - down)
        values[f".:{side}_down"] = down + 2 if frame >= down + 2 else -1
        values[f".:{side}_up"] = up + 2 if frame >= up + 2 else -1
    for edge, at in zip(("down", "up"), span("move_left")):
        when = math.ceil(at * fps / hz)
        values[f".:idle_{edge}"] = when if idle > when else -1
    return values


def _plain(value):
    """JSON from the exported player carries every number as a float; booleans stay distinct."""
    return ("number", float(value)) if type(value) in (int, float) else (type(value).__name__, value)


def _run_problems(label: str, run: dict, hz: int, fps: int, frames: list[int]) -> list[str]:
    problems = []
    if not (run.get("ended_by") == "duration" and run.get("exit_code") == 0 and run.get("errors") == []
            and run.get("warnings") == [] and not run.get("truncated") and not run.get("encoder_truncated")):
        problems.append(f"{label} run did not finish cleanly")
    if run.get("physics_fps") != hz or run.get("fps") != fps:
        problems.append(f"{label} run used the wrong physics or render rate")
    rows = run.get("probes")
    if not isinstance(rows, list) or [_plain(row.get("frame")) for row in rows] != [_plain(f) for f in frames]:
        return problems + [f"{label} run sampled other frames than {frames}"]
    for row in rows:
        frame = int(row["frame"])
        expected, got = _expected(frame, hz, fps), row.get("values", {})
        if type(row.get("t")) not in (int, float) or not math.isclose(row["t"], frame / hz, rel_tol=0, abs_tol=1e-9):
            return problems + [f"{label} frame {frame}: time {row.get('t')!r}, expected {frame / hz!r}"]
        if set(got) != set(expected):
            return problems + [f"{label} frame {frame}: sampled paths differ"]
        for path, want in expected.items():
            if _plain(got[path]) != _plain(want):
                return problems + [f"{label} frame {frame}: {path} is {got[path]!r}, expected {want!r}"]
    return problems


def check_template_timing(client) -> list[str]:
    """Problems found comparing game_run with the official template; raises on unusable setup."""
    def call(tool: str, **arguments) -> dict:
        return addons_call(client, tool, arguments)

    before = call("settings_get", keys=[MAIN_KEY, RATE_KEY])
    original = {row.get("key"): row.get("value") for row in before.get("settings", [])}
    addons_require(set(original) == {MAIN_KEY, RATE_KEY} and before.get("unknown_keys") == []
                   and isinstance(original[MAIN_KEY], str) and type(original[RATE_KEY]) is int,
                   "template timing could not read the project settings")
    actions = {name for _, name, _ in EVENTS}
    addons_require(actions <= set(call("project_info").get("input_actions", [])),
                   "template timing needs the fixture's input actions")
    call("script_write", path=SCRIPT, source=SOURCE)
    call("scene_build", path=SCENE, nodes=[{"name": "Timing", "type": "Node2D", "script": SCRIPT}])
    problems: list[str] = []
    current = dict(original)

    def setting(key: str, value) -> None:
        if current[key] != value:
            call("settings_set", key=key, value=value)
            current[key] = value

    try:
        setting(MAIN_KEY, SCENE)
        for hz, fps in RATES:
            setting(RATE_KEY, hz)
            last = round(SECONDS * hz)
            frames = list(range(last + 1))
            addons_require(last / hz == SECONDS and max(at for at, _, _ in EVENTS) < last, "template timing schedule does not fit")
            plan = {"duration": SECONDS, "fps": fps,
                    "timeline": [{"t": at / hz, "action": name, "pressed": pressed} for at, name, pressed in EVENTS],
                    "probes": [{"path": path, "every": 1 / hz} if path == ".:ticks"
                               else {"path": path, "at": [frame / hz for frame in frames]}
                               for path in _expected(0, hz, fps)]}
            data = call("game_run", scene=SCENE, **plan)
            template = call("game_run_template", preset=PRESET, timeout=120, **plan)
            export = template["export"]
            addons_require(export.get("template") == {"source": "official"} and not export.get("editor_diagnostics_truncated")
                           and all(export.get(k) == [] for k in ("errors", "warnings", "editor_errors", "editor_warnings")),
                           "template timing needs a clean official export")
            label = f"timing {hz} Hz at {fps} FPS"
            if template.get("scripted_complete") is not True:
                problems.append(f"{label} template driver did not complete")
            if [line for line in template["log"] if line.startswith("TIMING_EXIT ")] != [f"TIMING_EXIT {last}"]:
                problems.append(f"{label} template did not exit after exactly {last} ticks")
            if data.get("frames") != last:
                problems.append(f"{label} data run counted {data.get('frames')!r} frames, expected {last}")
            problems.extend(_run_problems(f"{label} data", data, hz, fps, frames))
            problems.extend(_run_problems(f"{label} template", template, hz, fps, frames))
        # A successful process exit can still leave a plan unfinished. At the
        # exact deadline the driver must preserve the game's nonzero code.
        setting(RATE_KEY, 30)
        for ticks, code in ((6, 0), (3, 17)):
            stopped = call("game_run_template", preset=PRESET, timeout=120, duration=ticks / 30, fps=30,
                           user_args=["--timing-quit"] + (["--nonzero"] if code else []),
                           probes=[{"path": ".:ticks", "every": 1 / 30}])
            if (stopped["exit_code"] != code or "TIMING_EXIT 3" not in stopped["log"] or stopped["warnings"]
                    or stopped["ended_by"] != ("exited" if code else "duration")):
                problems.append(f"timing {ticks} ticks: game exit lost")
            if ticks > 3 and (stopped["scripted_complete"] or not stopped["errors"]):
                problems.append("template accepted a premature quit")
            if ticks == 3 and (not stopped["scripted_complete"] or stopped["errors"]
                               or [s["values"][".:ticks"] for s in stopped["probes"]] != [0, 1, 2, 3]):
                problems.append("template lost the game's last tick")
    finally:
        for key, value in original.items():
            setting(key, value)
    after = call("settings_get", keys=[MAIN_KEY, RATE_KEY])
    addons_require({row.get("key"): row.get("value") for row in after.get("settings", [])} == original,
                   "template timing left project settings changed")
    return problems
