"""game_run motion_3d NavigationAgent3D coverage for the MCP gate.

Runs a temporary headless fixture with one stored navigation mesh of two disconnected 8 x 4 and
4 x 4 islands. Agents: one walks to a reachable goal (following, then reached), one stands still
with a goal on the other island (unreachable, path ends at the island edge), one has a goal but is
never queried by the game, one never gets a goal, one queries once and then gets a new goal it
never queries, one holds a cached following path in place until frame 60 and then walks, and one has no
Node3D parent. With stuck_distance, agent rows gain pursuit_elapsed, pursuit_distance and
pursuit_stalled only for uninterrupted following by the same agent and parent.
Sampling must report the cached path only. The game
counts path_changed per agent on a marker node, and a densely sampled run must end in the same
state as a run sampled once. Expected values are hand-computed from the geometry below.
"""
from __future__ import annotations

import math
from pathlib import Path

import rah_build

from .addons import addons_call, addons_require
from .common import fresh_fixture, initialize, start_client

PROJECT = """config_version=5

[application]

config/name="RAH Agent Motion Fixture"
run/main_scene="res://arena.tscn"
config/features=PackedStringArray("4.4")

[navigation]

; Complete map setup before the first query so worker timing cannot add path_changed signals.
world/map_use_async_iterations=false
world/region_use_async_iterations=false

[rendering]

renderer/rendering_method="gl_compatibility"
"""

# Queries start at physics frame 5, after the first map synchronization.
# Counter.position[slot] holds the number of path_changed signals of that agent.
PILOT = """extends Node3D

enum Mode { WALK, STAND, SLEEP, STALE, HOLD }

@export var mode: Mode = Mode.WALK
@export var goal: Vector3 = Vector3.ZERO
@export var detour: Vector3 = Vector3.ZERO
@export var slot: int = -1

var frames: int = 0
var changes: int = 0

@onready var agent: NavigationAgent3D = $Agent
@onready var counter: Node3D = $"../Counter"


func _ready() -> void:
\tagent.path_changed.connect(_on_path_changed)
\tagent.target_position = goal


func _on_path_changed() -> void:
\tchanges += 1
\tif slot >= 0:
\t\tvar tally: Vector3 = counter.position
\t\ttally[slot] = float(changes)
\t\tcounter.position = tally


func _physics_process(_delta: float) -> void:
\tframes += 1
\tif frames < 5 or mode == Mode.SLEEP:
\t\treturn
\tif mode == Mode.STALE:
\t\tif frames == 10:
\t\t\tvar _first: Vector3 = agent.get_next_path_position()
\t\telif frames == 40:
\t\t\tagent.target_position = detour
\t\treturn
\tif agent.is_navigation_finished():
\t\treturn
\tvar next: Vector3 = agent.get_next_path_position()
\tif mode == Mode.WALK or (mode == Mode.HOLD and frames > 60):
\t\tglobal_position = global_position.move_toward(next, 0.1)
"""

AT = "Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, {}, {}, {})"

# name: (position, mode, goal, detour, counter slot)
PILOTS = {
    "Walker": ((-3, 0, 0), 0, (3, 0, 0), (0, 0, 0), 0),
    "Blocked": ((0, 0, 1), 1, (10, 0, 1), (0, 0, 0), -1),
    "Sleeper": ((-3, 0, 1.5), 2, (3, 0, 1.5), (0, 0, 0), 1),
    "Stale": ((-3, 0, -1), 3, (2, 0, -1), (-1, 0, 1.5), 2),
    "Holder": ((-3, 0, 0.5), 4, (3, 0, 0.5), (0, 0, 0), -1),
}
IDLE = (0, 0, -1.5)


def _scene() -> str:
    text = ('[gd_scene load_steps=3 format=3]\n\n[ext_resource type="Script" path="res://pilot.gd" id="1_pilot"]\n\n'
            '[sub_resource type="NavigationMesh" id="nav"]\n'
            "vertices = PackedVector3Array(-4, 0, -2, -4, 0, 2, 4, 0, 2, 4, 0, -2, 8, 0, -2, 8, 0, 2, 12, 0, 2, 12, 0, -2)\n"
            "polygons = [PackedInt32Array(0, 1, 2, 3), PackedInt32Array(4, 5, 6, 7)]\n\n"
            '[node name="Arena" type="Node3D"]\n\n'
            '[node name="Region" type="NavigationRegion3D" parent="."]\nnavigation_mesh = SubResource("nav")\n\n'
            '[node name="Counter" type="Node3D" parent="."]\n\n')
    for name, (at, mode, goal, detour, slot) in PILOTS.items():
        text += (f'[node name="{name}" type="Node3D" parent="."]\ntransform = {AT.format(*at)}\n'
                 f'script = ExtResource("1_pilot")\nmode = {mode}\ngoal = Vector3{goal}\ndetour = Vector3{detour}\n'
                 f'slot = {slot}\n\n[node name="Agent" type="NavigationAgent3D" parent="{name}"]\n\n')
    text += (f'[node name="Idle" type="Node3D" parent="."]\ntransform = {AT.format(*IDLE)}\n\n'
             '[node name="Agent" type="NavigationAgent3D" parent="Idle"]\n\n'
             '[node name="Loose" type="Node" parent="."]\n\n'
             '[node name="Agent" type="NavigationAgent3D" parent="Loose"]\n')
    return text


NODES = [name + "/Agent" for name in PILOTS] + ["Idle/Agent", "Loose/Agent", "Counter", "Missing"]
PURSUIT = {"pursuit_elapsed", "pursuit_distance", "pursuit_stalled"}
STATES = {"no_path", "unreachable", "following", "reached", "unavailable"}


def _vec(got, want, eps=2e-3):
    return (isinstance(got, list) and len(got) == 3
            and all(isinstance(g, (int, float)) and abs(g - w) <= eps for g, w in zip(got, want)))


def _rounded(value):
    if isinstance(value, float):
        return round(value, 4)
    if isinstance(value, list):
        return [_rounded(v) for v in value]
    if isinstance(value, dict):
        return {k: _rounded(v) for k, v in value.items()}
    return value


def _agent(row, name, state, target, distance=None, final=None, what=""):
    """Check one agent object and return it. final=None means no path, so no final_position."""
    what = f"{name} at frame {row['frame']}{what}"
    obj = next((o for o in row["objects"] if o.get("node") == name + "/Agent"), None)
    addons_require(isinstance(obj, dict) and obj.get("status") == "ok" and obj.get("type") == "NavigationAgent3D",
                   what + ": not an ok agent object")
    addons_require(state is None or obj.get("navigation_status") == state, f"{what}: navigation_status is not {state}")
    addons_require(_vec(obj.get("target"), target), what + ": target differs")
    addons_require(isinstance(obj.get("target_distance"), (int, float)) and math.isfinite(obj["target_distance"])
                   and (distance is None or abs(obj["target_distance"] - distance) <= 2e-3), what + ": target_distance differs")
    size, index = obj.get("path_size"), obj.get("path_index")
    addons_require(type(size) is int and type(index) is int, what + ": path_size or path_index is not an integer")
    if final is None:
        addons_require(size == 0 and index == 0 and "final_position" not in obj, what + ": reports a path it never computed")
    else:
        addons_require(size >= 2 and 0 <= index < size and _vec(obj.get("final_position"), final), what + ": cached path differs")
    return obj


def check_agent_motion(cfg: rah_build.Config, tmp: Path) -> None:
    from .protocol import protocol_snapshot

    project = fresh_fixture(tmp, "agent-motion-project")
    for old in project.glob("main.*"):
        old.unlink()
    for name, text in {"project.godot": PROJECT, "pilot.gd": PILOT, "arena.tscn": _scene()}.items():
        (project / name).write_text(text, encoding="utf-8", newline="\n")
    client = start_client(cfg, project, tmp / "agent-motion-data", "agent-motion")

    def run(at, nodes=NODES, **opt):
        data = addons_call(client, "game_run", {"scene": "res://arena.tscn", "duration": 2,
                                                "motion_3d": {"at": at, "nodes": nodes, **opt}})
        addons_require(data.get("exit_code") == 0 and not data.get("errors") and not data.get("warnings"),
                       "motion_3d run failed")
        rows = data.get("motion_3d")
        addons_require(isinstance(rows, list) and len(rows) == len(at), "game_run motion_3d rows differ from request")
        for row, t in zip(rows, at):
            addons_require(isinstance(row, dict) and row.get("status") == "ok" and type(row.get("frame")) is int
                           and row["frame"] == round(t * 60) and isinstance(row.get("t"), (int, float))
                           and abs(row["t"] - row["frame"] / 60) < 1e-6 and isinstance(row.get("objects"), list)
                           and [o.get("node") for o in row["objects"]] == nodes, "motion_3d row malformed")
            if "stuck_distance" not in opt:
                addons_require(not any(PURSUIT & o.keys() for o in row["objects"]), "pursuit fields without stuck_distance")
        return rows

    def check(row):
        """Checks that hold at every sampled frame from 0.25 s on; returns (walker, stale, tally)."""
        frame = row["frame"]
        if frame < 60:
            walker = _agent(row, "Walker", "following", (3, 0, 0), final=(3, 0, 0))
            addons_require(walker["target_distance"] > 1.5, "Walker arrived too early")
        else:
            # It stops within the default 1 m target_desired_distance, moving 0.1 m per frame.
            walker = _agent(row, "Walker", "reached", (3, 0, 0), final=(3, 0, 0))
            addons_require(0.85 <= walker["target_distance"] <= 1.01, "Walker did not stop at the goal")
        # The goal is on the other island: the path ends at the nearest edge point of this one.
        _agent(row, "Blocked", "unreachable", (10, 0, 1), distance=10, final=(4, 0, 1))
        # Never queried by the game, so there is no path to report however often it is sampled.
        _agent(row, "Sleeper", "no_path", (3, 0, 1.5), distance=6)
        _agent(row, "Idle", "no_path", (0, 0, 0), distance=1.5)
        if frame < 40:
            stale = _agent(row, "Stale", "following", (2, 0, -1), distance=5, final=(2, 0, -1))
        else:
            # Setting a new goal clears the old path until the next query.
            stale = _agent(row, "Stale", "no_path", (-1, 0, 1.5), distance=math.hypot(2, 2.5))
        by_node = {o["node"]: o for o in row["objects"]}
        loose = by_node["Loose/Agent"]
        addons_require(loose.get("status") == "ok" and loose.get("type") == "NavigationAgent3D"
                       and loose.get("navigation_status") == "unavailable" and "final_position" not in loose,
                       "agent without a Node3D parent is not unavailable")
        addons_require(by_node["Missing"].get("status") == "missing" and "navigation_status" not in by_node["Missing"],
                       "missing node not reported")
        for obj in row["objects"]:
            addons_require("navigation_status" not in obj or obj["navigation_status"] in STATES, "unknown navigation_status")
        tally = by_node["Counter"]
        addons_require(tally.get("status") == "ok" and tally.get("type") == "Node3D"
                       and "navigation_status" not in tally and isinstance(tally.get("position"), list)
                       and len(tally["position"]) == 3, "plain Node3D object differs")
        changed = tally["position"]
        addons_require(changed[0] == 1 and changed[1] == 0 and changed[2] == 1,
                       f"path_changed counts differ at frame {frame}: sampling advanced navigation")
        return walker, stale, changed

    try:
        initialize(client)
        root = Path(addons_call(client, "host_info")["project"]["path"])
        before = protocol_snapshot(root)
        tools = client.request("tools/list")["result"]["tools"]
        schema = next(t["inputSchema"] for t in tools if t["name"] == "game_run")["properties"].get("motion_3d", {})
        addons_require({"at", "nodes"} <= set(schema.get("properties", {})) and "at" in schema.get("required", [])
                       and schema.get("additionalProperties") is False, "motion_3d schema differs")

        # Eight samples against one: sampling more often must not change where the game ends up.
        dense = run([i / 4 for i in range(1, 9)])
        addons_require([r["frame"] for r in dense] == [15 * i for i in range(1, 9)], "motion_3d frames differ")
        seen = [check(row) for row in dense]
        addons_require(seen[0][0]["target_distance"] > 4.4, "Walker moved before its first query")
        addons_require(len({s[2][0] for s in seen}) == 1, "Walker path changed after its only goal was set")
        # The cached path must stay put until the game changes the goal at frame 40.
        addons_require(len({(s[1]["path_size"], s[1]["path_index"]) for s in seen[:2]}) == 1,
                       "sampling advanced an idle agent's path")
        sparse = run([2])
        check(sparse[0])

        # Counter is the only spatial node and has interval fields only in the dense run.
        def final_state(row):
            return [o["position"] if o["node"] == "Counter" else o for o in row["objects"]]

        addons_require(_rounded(final_state(sparse[0])) == _rounded(final_state(dense[-1])),
                       "dense sampling changed the final navigation state")

        # Pursuit, opted in. Frames 15, 30, 45, 75, 120. Walker follows and moves, then reaches;
        # Holder follows in place until frame 60 (stalled), then recovers; Stale follows in place and
        # then loses its path at frame 40. Pursuit fields appear only between two following samples.
        rows = run([0.25, 0.5, 0.75, 1.25, 2], stuck_distance=0.5)
        addons_require([r["frame"] for r in rows] == [15, 30, 45, 75, 120], "pursuit frames differ")

        def pursuit(row, name, want):
            """want None: no pursuit fields; otherwise (elapsed, distance or None, stalled)."""
            obj = next(o for o in row["objects"] if o["node"] == name)
            what = f"pursuit {name} at frame {row['frame']}"
            if want is None:
                addons_require(not PURSUIT & obj.keys(), what + ": pursuit fields outside a following interval")
                return
            elapsed, distance, stalled = want
            addons_require(PURSUIT <= obj.keys() and obj.get("navigation_status") == "following", what + ": pursuit fields missing")
            addons_require(isinstance(obj["pursuit_elapsed"], (int, float)) and abs(obj["pursuit_elapsed"] - elapsed) < 1e-6,
                           what + ": pursuit_elapsed differs")
            got = obj["pursuit_distance"]
            addons_require(isinstance(got, (int, float)) and not isinstance(got, bool) and math.isfinite(got) and got >= 0
                           and (distance is None or abs(got - distance) <= 0.15), what + ": pursuit_distance differs")
            addons_require(obj["pursuit_stalled"] is stalled and stalled is (got <= 0.5), what + ": pursuit_stalled differs")

        for row in rows:
            for name in ("Blocked", "Sleeper", "Idle", "Loose"):
                pursuit(row, name + "/Agent", None)
        for name in ("Walker", "Holder", "Stale"):
            pursuit(rows[0], name + "/Agent", None)  # first sample
        pursuit(rows[1], "Walker/Agent", (0.25, 1.5, False))
        pursuit(rows[2], "Walker/Agent", (0.25, 1.5, False))
        pursuit(rows[3], "Walker/Agent", None)  # reached
        pursuit(rows[4], "Walker/Agent", None)
        pursuit(rows[1], "Holder/Agent", (0.25, 0, True))  # real cached path, parent stationary
        pursuit(rows[2], "Holder/Agent", (0.25, 0, True))
        pursuit(rows[3], "Holder/Agent", (0.5, None, False))  # recovered: walking again
        addons_require(rows[3]["objects"][NODES.index("Holder/Agent")]["pursuit_distance"] > 1, "Holder did not recover")
        pursuit(rows[4], "Holder/Agent", None)  # reached
        pursuit(rows[1], "Stale/Agent", (0.25, 0, True))
        pursuit(rows[2], "Stale/Agent", None)  # path cleared at frame 40: interruption
        pursuit(rows[3], "Stale/Agent", None)
        # Tracking pursuit every tick must leave the game and cached route untouched.
        control = run([0.25, 0.5, 0.75, 1.25, 2])
        for tracked, original in zip(rows, control, strict=True):
            for obj, baseline in zip(tracked["objects"], original["objects"], strict=True):
                state = {k: v for k, v in obj.items() if k not in PURSUIT and k != "stuck"}
                addons_require(_rounded(state) == _rounded(baseline), "pursuit changed " + obj["node"])

        # A subset in another order, and nothing unless asked for.
        rows = run([0.25, 2], ["Sleeper/Agent", "Blocked/Agent"])
        for row in rows:
            _agent(row, "Sleeper", "no_path", (3, 0, 1.5), distance=6)
            _agent(row, "Blocked", "unreachable", (10, 0, 1), distance=10, final=(4, 0, 1))
        data = addons_call(client, "game_run", {"scene": "res://arena.tscn", "duration": 2})
        addons_require(data.get("exit_code") == 0 and not data.get("errors") and "motion_3d" not in data,
                       "motion_3d reported when omitted")

        addons_require(protocol_snapshot(root) == before, "sampling changed the project")
    finally:
        client.close()
