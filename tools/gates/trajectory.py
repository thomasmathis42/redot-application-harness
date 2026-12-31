"""M10.4c. game_run motion_3d trajectory regression coverage for the MCP gate.

Runs a temporary data-only 3D fixture headless. A driver script moves plain Node3D markers on fixed
physics frames: one moves then stops, one goes out and back (net displacement zero, distance two),
one rides a translated parent, one is replaced by a new node of the same name, one is freed, and
one is a plain Node. Requested samples report world positions and, only when continuous with the
previous requested sample, elapsed time, net displacement, summed tick distance, speed and (only
when opted in) stuck. Also covers an early quit, omission, compatibility with physics_3d and
view_3d, the accepted limits and argument refusals that touch nothing.

M10.8. Opt-in forward_axis: unit world facing from the signed local Z, facing_dot against the net
displacement and moving_backward, for both signs on the same motion, a turned and scaled node, a
turned parent, and no dot on a first sample, a replacement, a stationary or a zero-net interval.
Also backward_distance (summed step lengths whose direction dots the facing below -0.5) and
backward_fraction (over distance), including an out-and-back along the facing with zero net, and
neither on a first sample, a replacement or an interval without movement.
"""
from __future__ import annotations

from pathlib import Path

import rah_build

from .addons import addons_call, addons_require
from .common import fresh_fixture, initialize, start_client

PROJECT = """config_version=5

[application]

config/name="RAH Trajectory Fixture"
run/main_scene="res://track.tscn"
config/features=PackedStringArray("4.4")

[rendering]

renderer/rendering_method="gl_compatibility"
"""

# All motion happens on physics frames 6..35; the replacement happens at frame 30.
DRIVER = """extends Node3D

@export var quit_at := 0
var frames := 0

func _physics_process(_delta: float) -> void:
\tframes += 1
\tif frames > 5 and frames <= 35:
\t\t$Runner.position.x += 0.1
\tif frames > 5 and frames <= 15:
\t\t$Shuttle.position.x += 0.1
\t\t$Carrier.position.y += 0.1
\telif frames > 15 and frames <= 25:
\t\t$Shuttle.position.x -= 0.1
\tif frames == 30:
\t\tvar old := $Swap
\t\tremove_child(old)
\t\told.queue_free()
\t\tvar fresh := Node3D.new()
\t\tfresh.name = "Swap"
\t\tfresh.position = Vector3(0, 0, -7)
\t\tadd_child(fresh)
\t\t$Ghost.queue_free()
\tif frames == quit_at:
\t\tget_tree().quit()
"""

ANIMATION = """extends Node3D

var playback: AnimationNodeStateMachinePlayback
var frames: int = 0

func _ready() -> void:
\tvar player := AnimationPlayer.new()
\tplayer.name = "Player"
\tadd_child(player)
\tvar library := AnimationLibrary.new()
\tvar machine := AnimationNodeStateMachine.new()
\tfor clip: String in ["Wait", "Walk"]:
\t\tlibrary.add_animation(clip, Animation.new())
\t\tvar state := AnimationNodeAnimation.new()
\t\tstate.animation = clip
\t\tmachine.add_node(clip, state)
\tplayer.add_animation_library("", library)
\tvar tree := AnimationTree.new()
\ttree.name = "Tree"
\ttree.tree_root = machine
\ttree.anim_player = NodePath("../Player")
\tadd_child(tree)
\ttree.active = true
\tplayback = tree.get("parameters/playback")
\tplayback.start("Wait")

func _physics_process(_delta: float) -> void:
\tframes += 1
\tif frames == 20:
\t\tplayback.start("Walk")
\tif frames == 45:
\t\t$Tree.active = false
\tif frames == 50:
\t\tvar root := AnimationNodeAnimation.new()
\t\troot.animation = "Walk"
\t\t$Tree.tree_root = root
\t\t$Tree.active = true
"""

# Motion on physics frames 6..35, one-off steps at frame 10, replacement at frame 30.
FACING = """extends Node3D

var frames := 0

func _ready() -> void:
\t$Turned.rotation.y = PI
\t$Turned.scale = Vector3(3, 3, 3)
\t$Pivot.rotation.y = PI / 2.0

func _physics_process(_delta: float) -> void:
\tframes += 1
\tif frames > 5 and frames <= 35:
\t\t$Ahead.position.z -= 0.1
\t\t$Turned.position.z -= 0.1
\t\t$Pivot/Child.position.z -= 0.1
\t\t$Drift.position += Vector3(0.1, 0, 0.05)
\t\t$Retreat.position += Vector3(0.1, 0, 0.1)
\tif frames > 5 and frames <= 15:
\t\t$Loop.position.x += 0.1
\telif frames > 15 and frames <= 25:
\t\t$Loop.position.x -= 0.1
\tif frames > 5 and frames <= 15:
\t\t$Pace.position.z -= 0.1
\telif frames > 15 and frames <= 25:
\t\t$Pace.position.z += 0.1
\tif frames == 10:
\t\t$Creep.position.x += 0.000001
\t\t$Nudge.position.z += 0.0001
\tif frames == 30:
\t\tvar old := $Swap
\t\tremove_child(old)
\t\told.queue_free()
\t\tvar fresh := Node3D.new()
\t\tfresh.name = "Swap"
\t\tfresh.position = Vector3(0, 0, -7)
\t\tadd_child(fresh)
"""

AT = "Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, {}, {}, {})"


def _node(name: str, kind: str = "Node3D", parent: str = ".", at: tuple | None = None) -> str:
    text = f'[node name="{name}" type="{kind}" parent="{parent}"]\n'
    return text + (f"transform = {AT.format(*at)}\n" if at else "") + "\n"


def _scene(quit_at: int = 0, script: str = "driver") -> str:
    text = ('[gd_scene load_steps=2 format=3]\n\n'
            f'[ext_resource type="Script" path="res://{script}.gd" id="1_driver"]\n\n'
            '[node name="Track" type="Node3D"]\nscript = ExtResource("1_driver")\n')
    if script != "driver":
        return text
    text += (f"quit_at = {quit_at}\n" if quit_at else "") + "\n"
    text += _node("Runner") + _node("Shuttle", at=(0, 2, 0)) + _node("Carrier", at=(10, 0, 0))
    text += _node("Rider", parent="Carrier", at=(0, 0, 5)) + _node("Swap", at=(0, 0, 7))
    text += _node("Ghost", at=(1, 1, 1)) + _node("Plain", kind="Node")
    return text


def _facing_scene() -> str:
    text = ('[gd_scene load_steps=2 format=3]\n\n'
            '[ext_resource type="Script" path="res://facing.gd" id="1_driver"]\n\n'
            '[node name="Track" type="Node3D"]\nscript = ExtResource("1_driver")\n\n')
    text += _node("Ahead") + _node("Turned", at=(5, 0, 0)) + _node("Pivot", at=(0, 0, 20))
    text += _node("Child", parent="Pivot") + _node("Drift", at=(0, 3, 0)) + _node("Retreat", at=(0, 6, 0))
    text += _node("Still", at=(9, 9, 9)) + _node("Loop", at=(0, 2, 0)) + _node("Swap", at=(0, 0, 7))
    text += _node("Creep") + _node("Nudge") + _node("Pace", at=(0, -3, 0)) + _node("Plain", kind="Node")
    return text


# Per node for forward_axis "-z": start, position at frame 45, facing, dot over 0..45 (None: no dot).
# "+z" negates facing and dot. Turned is yawed 180 and scaled 3; Pivot is yawed 90 so its local +Z
# is world +X and Child's local -Z step moves it along world -X.
FACING_CASES = {
    "Ahead": ([0, 0, 0], [0, 0, -3], [0, 0, -1], 1.0),
    "Turned": ([5, 0, 0], [5, 0, -3], [0, 0, 1], -1.0),
    "Pivot/Child": ([0, 0, 20], [-3, 0, 20], [-1, 0, 0], 1.0),
    "Drift": ([0, 3, 0], [3, 3, 1.5], [0, 0, -1], -0.4472),    # 116.6 degrees off: above -0.5
    "Retreat": ([0, 6, 0], [3, 6, 3], [0, 0, -1], -0.7071),    # 135 degrees off: backward
    "Still": ([9, 9, 9], [9, 9, 9], [0, 0, -1], None),
    "Loop": ([0, 2, 0], [0, 2, 0], [0, 0, -1], None),          # travelled two, net zero
    "Creep": ([0, 0, 0], [0, 0, 0], [0, 0, -1], None),         # net 1e-6, under the 1e-5 floor
    "Nudge": ([0, 0, 0], [0, 0, 0.0001], [0, 0, -1], -1.0),    # net 1e-4, over the floor
    "Pace": ([0, -3, 0], [0, -3, 0], [0, 0, -1], None),         # one forward, one back along Z
}
# Per node over 0..45: (backward_distance under "-z", under "+z", distance). Creep is not checked.
BACKWARD = {
    "Ahead": (0, 3, 3), "Turned": (3, 0, 3), "Pivot/Child": (0, 3, 3), "Drift": (0, 0, 3.3541),
    "Retreat": (4.2426, 0, 4.2426), "Still": None, "Loop": (0, 0, 2), "Nudge": (0.0001, 0, 0.0001),
    "Pace": (1, 1, 2),
}
FACING_NODES = [*FACING_CASES, "Swap", "Plain", "Missing"]
FACING_KEYS = {"facing", "facing_dot", "moving_backward"}
BACK_KEYS = {"backward_distance", "backward_fraction"}

NODES = ["Runner", "Shuttle", "Carrier/Rider", "Swap", "Ghost", "Plain", "Missing"]
BASE = {"node", "status", "type", "position"}
METRICS = {"elapsed", "displacement", "distance", "speed"}
EPS = 2e-3


def _near(got, want) -> bool:
    return isinstance(got, (int, float)) and not isinstance(got, bool) and abs(got - want) <= EPS


def _vec(got, want) -> bool:
    return isinstance(got, list) and len(got) == 3 and all(_near(g, w) for g, w in zip(got, want))


def _ok(obj, node, position, what, kind="Node3D"):
    addons_require(isinstance(obj, dict) and obj.get("node") == node and obj.get("status") == "ok"
                   and obj.get("type") == kind, f"{what}: not an ok row for {node}")
    addons_require(_vec(obj.get("position"), position), f"{what}: world position differs")


def _fresh(obj, what):
    addons_require(set(obj) == BASE, f"{what}: metrics present without continuity")


def _moved(obj, what, elapsed, displacement, distance, stuck=None):
    keys = BASE | METRICS | ({"stuck"} if stuck is not None else set())
    addons_require(set(obj) == keys, f"{what}: metric keys differ")
    addons_require(_near(obj["elapsed"], elapsed) and _near(obj["displacement"], displacement)
                   and _near(obj["distance"], distance), f"{what}: elapsed, displacement or distance differs")
    addons_require(_near(obj["speed"], distance / elapsed), f"{what}: speed is not distance over elapsed")
    if stuck is not None:
        addons_require(obj["stuck"] is stuck, f"{what}: stuck differs")


def _faced(obj, what, facing, sign, continuous, dot=None, stuck=False, back=None):
    """Exact keys: facing always, metrics when continuous, dot and moving_backward only with a dot,
    backward_* only with back = (backward_distance, distance); back "any" skips that check."""
    keys = BASE | {"facing"} | (METRICS if continuous else set()) | ({"stuck"} if stuck and continuous else set())
    keys |= {"facing_dot", "moving_backward"} if dot is not None else set()
    if back == "any":
        keys |= BACK_KEYS & obj.keys()
    elif back is not None:
        keys |= BACK_KEYS
        length, travel = back
        addons_require(_near(obj.get("backward_distance"), length) and 0 <= obj["backward_distance"] <= obj["distance"] + 1e-9
                       and _near(obj.get("backward_fraction"), length / travel)
                       and 0 <= obj["backward_fraction"] <= 1, f"{what}: backward_distance or backward_fraction differs")
    addons_require(set(obj) == keys, f"{what}: facing keys differ, got {sorted(obj)}")
    got = obj["facing"]
    addons_require(_vec(got, [sign * v for v in facing]) and abs(sum(v * v for v in got) - 1) < 1e-3,
                   f"{what}: facing is not the signed unit local Z in world space")
    if dot is not None:
        addons_require(_near(obj["facing_dot"], sign * dot) and obj["moving_backward"] is (sign * dot < -0.5),
                       f"{what}: facing_dot or moving_backward differs")
    if "stuck" in keys:
        addons_require(type(obj["stuck"]) is bool, f"{what}: stuck is not a boolean")


def check_trajectory(cfg: rah_build.Config, tmp: Path) -> None:
    from .protocol import protocol_error_code, protocol_snapshot

    project = fresh_fixture(tmp, "trajectory-project")
    for old in project.glob("main.*"):
        old.unlink()
    files = {"project.godot": PROJECT, "driver.gd": DRIVER, "track.tscn": _scene(), "quit.tscn": _scene(50),
             "animation.gd": ANIMATION, "animation.tscn": _scene(script="animation"),
             "facing.gd": FACING, "facing.tscn": _facing_scene()}
    for name, text in files.items():
        (project / name).write_text(text, encoding="utf-8", newline="\n")
    client = start_client(cfg, project, tmp / "trajectory-data", "trajectory")

    def run(motion, scene="res://track.tscn", **extra):
        data = addons_call(client, "game_run", dict(scene=scene, duration=1, motion_3d=motion, **extra))
        addons_require(data.get("exit_code") == 0 and not data.get("errors") and not data.get("warnings"),
                       "motion_3d run failed")
        rows = data.get("motion_3d")
        addons_require(isinstance(rows, list), "game_run lacks motion_3d")
        for row in rows:
            addons_require(isinstance(row, dict) and set(row) == {"frame", "t", "status", "objects"}
                           and row["status"] == "ok" and type(row["frame"]) is int
                           and isinstance(row["t"], (int, float)) and abs(row["t"] - row["frame"] / 60) < 1e-6
                           and isinstance(row["objects"], list)
                           and [o.get("node") for o in row["objects"]] == motion["nodes"],
                           "motion_3d row malformed")
        return rows, data

    def refused(motion, **extra):
        reply = client.request("tools/call", {"name": "game_run", "arguments": dict(
            scene="res://track.tscn", duration=1, motion_3d=motion, **extra)})
        return reply.get("error", {}).get("code") or protocol_error_code(reply.get("result", {}))

    try:
        initialize(client)
        root = Path(addons_call(client, "host_info")["project"]["path"])
        tools = client.request("tools/list")["result"]["tools"]
        schema = next(t["inputSchema"] for t in tools if t["name"] == "game_run")["properties"]["motion_3d"]
        addons_require(set(schema.get("properties", {})) == {"at", "nodes", "stuck_distance", "forward_axis"}
                       and sorted(schema.get("required", [])) == ["at", "nodes"]
                       and schema.get("additionalProperties") is False, "motion_3d schema differs")
        axis = schema["properties"]["forward_axis"]
        addons_require(isinstance(axis, dict) and axis.get("type") == "string" and sorted(axis.get("enum", [])) == ["+z", "-z"]
                       and "default" not in axis, "motion_3d forward_axis schema is not an optional -z/+z choice without a default")

        rows, _ = run({"at": [0.25, 0.5, 0.75, 1], "nodes": ["Tree", "Player"]}, scene="res://animation.tscn")
        trees = [r["objects"][0] for r in rows]
        addons_require([tree.get("state") for tree in trees] == ["Wait", "Walk", None, None]
                       and all(tree["active"] and tree["state_playing"] for tree in trees[:2])
                       and trees[2]["active"] is False and trees[3]["active"] is True, "animation tree states differ")
        for row in rows:
            player = row["objects"][1]
            addons_require(player["playing"] is False and player["position"] is None and player["length"] is None,
                           "idle player reported clip timing")

        # Frames 0, 45, 60: all motion is over by 45, the replacement happened at 30.
        for stuck_distance in (None, 0.5):
            motion = {"at": [0, 0.75, 1], "nodes": NODES}
            if stuck_distance is not None:
                motion["stuck_distance"] = stuck_distance
            opt = stuck_distance is not None
            rows, _ = run(motion)
            addons_require([r["frame"] for r in rows] == [0, 45, 60], "motion_3d frames differ")
            start, mid, end = (r["objects"] for r in rows)

            # The first sample has nothing to be continuous with.
            for obj, (node, pos) in zip(start, [("Runner", [0, 0, 0]), ("Shuttle", [0, 2, 0]),
                                                ("Carrier/Rider", [10, 0, 5]), ("Swap", [0, 0, 7]),
                                                ("Ghost", [1, 1, 1])]):
                _ok(obj, node, pos, "first sample")
                _fresh(obj, "first sample " + node)

            # Moving then stationary.
            _ok(mid[0], "Runner", [3, 0, 0], "runner moving")
            _moved(mid[0], "runner moving", 0.75, 3, 3, stuck=False if opt else None)
            _ok(end[0], "Runner", [3, 0, 0], "runner stopped")
            _moved(end[0], "runner stopped", 0.25, 0, 0, stuck=True if opt else None)
            # Out and back: net zero, travelled two; not stuck because distance counts.
            _ok(mid[1], "Shuttle", [0, 2, 0], "shuttle back")
            _moved(mid[1], "out and back", 0.75, 0, 2, stuck=False if opt else None)
            _moved(end[1], "shuttle idle", 0.25, 0, 0, stuck=True if opt else None)
            # World position follows a translated parent.
            _ok(mid[2], "Carrier/Rider", [10, 1, 5], "rider")
            _moved(mid[2], "translated parent", 0.75, 1, 1, stuck=False if opt else None)
            # A replaced node is a new object: no continuity until it is sampled twice.
            _ok(mid[3], "Swap", [0, 0, -7], "replacement")
            _fresh(mid[3], "replacement")
            _ok(end[3], "Swap", [0, 0, -7], "replacement later")
            _moved(end[3], "replacement later", 0.25, 0, 0, stuck=True if opt else None)
            # Freed, unsupported and never-present nodes carry no position or metrics.
            for row_objects in (start, mid, end):
                plain, missing = row_objects[5], row_objects[6]
                addons_require(plain.get("status") == "unsupported" and plain.get("type") == "Node"
                               and not (METRICS | {"position", "stuck"}) & plain.keys(), "plain Node not unsupported")
                addons_require(missing.get("status") == "missing"
                               and not (METRICS | {"position", "stuck"}) & missing.keys(), "absent node not missing")
            for obj in (mid[4], end[4]):
                addons_require(obj.get("status") == "missing" and not (METRICS | {"position", "stuck"}) & obj.keys(),
                               "freed node not missing")

        # Threshold zero is inclusive; the upper limit is accepted.
        rows, _ = run({"at": [0.75, 1], "nodes": ["Runner"], "stuck_distance": 0})
        _moved(rows[1]["objects"][0], "zero threshold", 0.25, 0, 0, stuck=True)
        rows, _ = run({"at": [0, 0.75], "nodes": ["Shuttle"], "stuck_distance": 1e9})
        _moved(rows[1]["objects"][0], "huge threshold", 0.75, 0, 2, stuck=True)

        # Neither 0 nor the final frame is required; limits are accepted.
        rows, _ = run({"at": [0.5], "nodes": ["Runner"]})
        addons_require(len(rows) == 1 and rows[0]["frame"] == 30, "single motion_3d sample differs")
        _fresh(rows[0]["objects"][0], "single sample")
        many = ["Runner"] + [f"Gone{i}" for i in range(15)]
        rows, _ = run({"at": [i / 8 for i in range(1, 9)], "nodes": many})
        addons_require(len(rows) == 8 and rows[-1]["frame"] == 60 and len(rows[0]["objects"]) == 16,
                       "motion_3d limits not accepted")

        # Nothing is reported unless asked for; physics_3d and view_3d run alongside.
        data = addons_call(client, "game_run", {"scene": "res://track.tscn", "duration": 1})
        addons_require(data.get("exit_code") == 0 and "motion_3d" not in data, "motion_3d reported when omitted")
        rows, data = run({"at": [0, 0.75], "nodes": ["Runner"]}, physics_3d={"at": [0.75], "nodes": ["Runner"]},
                         view_3d={"at": [0.25, 0.5], "points": [[1, 1]]})
        physics, views = data.get("physics_3d"), data.get("views_3d")
        addons_require(isinstance(physics, list) and [p.get("frame") for p in physics] == [45]
                       and isinstance(views, list) and [v.get("frame") for v in views] == [15, 30],
                       "motion_3d with physics_3d and view_3d differs")
        _moved(rows[1]["objects"][0], "alongside other probes", 0.75, 3, 3)

        # The game quits at frame 50: only frames that ran are reported.
        rows, data = run({"at": [0, 0.75, 1], "nodes": ["Runner"]}, scene="res://quit.tscn")
        addons_require([r["frame"] for r in rows] == [0, 45] and data.get("frames") == 50,
                       "motion_3d after an early end differs")
        _moved(rows[1]["objects"][0], "before early end", 0.75, 3, 3)

        # Facing. Same motion under both signs; stuck_distance rides along on one of them.
        for axis, sign, stuck in (("-z", 1, True), ("+z", -1, False)):
            motion = {"at": [0, 0.75, 1], "nodes": FACING_NODES, "forward_axis": axis}
            if stuck:
                motion["stuck_distance"] = 0.5
            rows, _ = run(motion, scene="res://facing.tscn")
            addons_require([r["frame"] for r in rows] == [0, 45, 60], "facing frames differ")
            start, mid, end = ({o["node"]: o for o in r["objects"]} for r in rows)
            for node, (origin, moved, facing, dot) in FACING_CASES.items():
                what = f"forward {axis} {node}"
                _ok(start[node], node, origin, what + " first")
                _faced(start[node], what + " first", facing, sign, False)
                _ok(mid[node], node, moved, what + " moving")
                spec = "any" if node == "Creep" else BACKWARD[node]
                back = spec if spec in ("any", None) else (spec[0 if sign == 1 else 1], spec[2])
                _faced(mid[node], what + " moving", facing, sign, True, dot, stuck, back)
                # 45..60 is stationary for every node: facing stays, the dot goes.
                _ok(end[node], node, moved, what + " stopped")
                _faced(end[node], what + " stopped", facing, sign, True, None, stuck)
            for node, net in (("Ahead", 3), ("Turned", 3), ("Pivot/Child", 3), ("Drift", 3.3541), ("Retreat", 4.2426)):
                addons_require(_near(mid[node]["displacement"], net) and _near(mid[node]["distance"], net),
                               f"forward {axis} {node}: displacement or distance differs")
            for node in ("Loop", "Pace"):
                addons_require(_near(mid[node]["displacement"], 0) and _near(mid[node]["distance"], 2),
                               f"facing {node} out and back metrics differ")
            # A replacement is a new object: facing but no continuity, then a stationary interval.
            _ok(start["Swap"], "Swap", [0, 0, 7], "facing swap first")
            _faced(start["Swap"], "facing swap first", [0, 0, -1], sign, False)
            _ok(mid["Swap"], "Swap", [0, 0, -7], "facing replacement")
            _faced(mid["Swap"], "facing replacement", [0, 0, -1], sign, False)
            _faced(end["Swap"], "facing replacement later", [0, 0, -1], sign, True, None, stuck)
            for objs in (start, mid, end):
                addons_require(objs["Plain"].get("status") == "unsupported" and objs["Missing"].get("status") == "missing"
                               and not (FACING_KEYS | BACK_KEYS | METRICS | {"position", "stuck"}) & (objs["Plain"].keys() | objs["Missing"].keys()),
                               "facing reported for a node that is not an ok Node3D")

        # Opt-out on the same motion: no facing keys at all.
        rows, _ = run({"at": [0, 0.75, 1], "nodes": ["Ahead", "Retreat", "Still"]}, scene="res://facing.tscn")
        for obj in rows[0]["objects"]:
            _fresh(obj, "facing opt-out first " + obj["node"])
        _moved(rows[1]["objects"][0], "facing opt-out ahead", 0.75, 3, 3)
        _moved(rows[1]["objects"][1], "facing opt-out retreat", 0.75, 4.2426, 4.2426)
        _moved(rows[2]["objects"][2], "facing opt-out still", 0.25, 0, 0)
        # A single sample has facing but nothing to measure against.
        rows, _ = run({"at": [0.5], "nodes": ["Turned"], "forward_axis": "+z"}, scene="res://facing.tscn")
        _faced(rows[0]["objects"][0], "single facing sample", [0, 0, 1], -1, False)
        # Only Node3D rows face anywhere: animation rows are unchanged.
        rows, _ = run({"at": [0.25, 0.5], "nodes": ["Tree", "Player"], "forward_axis": "-z"}, scene="res://animation.tscn")
        addons_require(all(not (FACING_KEYS | BACK_KEYS) & o.keys() for r in rows for o in r["objects"])
                       and [r["objects"][0].get("state") for r in rows] == ["Wait", "Walk"],
                       "forward_axis changed animation rows")

        before = protocol_snapshot(root)
        one = ["Runner"]
        bad = [
            {"at": [1], "nodes": one, "forward_axis": "z"}, {"at": [1], "nodes": one, "forward_axis": "-Z"},
            {"at": [1], "nodes": one, "forward_axis": "+x"}, {"at": [1], "nodes": one, "forward_axis": "-y"},
            {"at": [1], "nodes": one, "forward_axis": ""}, {"at": [1], "nodes": one, "forward_axis": " -z"},
            {"at": [1], "nodes": one, "forward_axis": 1}, {"at": [1], "nodes": one, "forward_axis": True},
            {"at": [1], "nodes": one, "forward_axis": None}, {"at": [1], "nodes": one, "forward_axis": ["-z"]},
            {"at": [0, 1], "forward_axis": "-z"},
            {"at": [], "nodes": one}, {"nodes": one}, {"at": [0, 1]}, {"at": [0, 1], "nodes": []},
            {"at": [0, 0.1, 0.2, 0.3, 0.4, 0.5, 0.6, 0.7, 1], "nodes": one},
            {"at": [0, 0.001], "nodes": one}, {"at": [0.5, 0.5], "nodes": one},
            {"at": [0, 2], "nodes": one}, {"at": [-1, 1], "nodes": one}, {"at": ["0"], "nodes": one},
            {"at": [True], "nodes": one},
            {"at": [1], "nodes": [f"N{i}" for i in range(17)]}, {"at": [1], "nodes": ["Runner", "Runner"]},
            {"at": [1], "nodes": ["/Track/Runner"]}, {"at": [1], "nodes": ["Carrier/../Runner"]},
            {"at": [1], "nodes": [""]}, {"at": [1], "nodes": ["%Runner"]}, {"at": [1], "nodes": ["Runner:position"]},
            {"at": [1], "nodes": "Runner"}, {"at": [1], "nodes": [1]},
            {"at": [1], "nodes": one, "stuck_distance": -1}, {"at": [1], "nodes": one, "stuck_distance": 1e9 + 1},
            {"at": [1], "nodes": one, "stuck_distance": "1"}, {"at": [1], "nodes": one, "stuck_distance": True},
            {"at": [1], "nodes": one, "stuck_distance": None},
        ]
        for motion in bad:
            addons_require(refused(motion) in (-32602, "bad_argument"), "motion_3d argument not refused: " + repr(motion)[:80])
        for extra in ({"interactive": "start"}, {"instances": ["a", "b"]}):
            for motion in ({"at": [0, 1], "nodes": one}, {"at": [0, 1], "nodes": one, "forward_axis": "-z"}):
                addons_require(refused(motion, **extra) == "bad_argument",
                               "motion_3d accepted outside a single noninteractive run")
        addons_require(refused({"at": [0, 1], "nodes": one, "extra": 1}) == -32602, "unknown motion_3d key not refused")
        addons_require(protocol_snapshot(root) == before, "motion_3d refusals changed the project")
    finally:
        client.close()
