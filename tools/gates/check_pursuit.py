"""game_run checks_3d.pursuit coverage for the MCP gate.

Runs a temporary headless fixture. Each scene has one stored 16 x 4 navigation plane, a matching
floor, a still Goal at (6, 0, 0) and CharacterBody3D actors following a NavigationAgent3D.
Compare a clear approach with a stalled actor, an unrelated route and a teammate in the way.
Actors in range strike the goal along a real ray, so cover stops their hit counter but not their approach.
"""
from __future__ import annotations

from pathlib import Path

import rah_build

from .addons import addons_call, addons_require
from .common import fresh_fixture, initialize, start_client
from .protocol import protocol_error_code

PROJECT = """config_version=5

[application]

config/name="RAH Pursuit Check Fixture"
run/main_scene="res://clean.tscn"
config/features=PackedStringArray("4.4")

[navigation]

world/map_use_async_iterations=false
world/region_use_async_iterations=false

[rendering]

renderer/rendering_method="gl_compatibility"
"""

ACTOR = """extends CharacterBody3D

enum Mode { CHASE, STALL, WRONG }

const STRIKE_RANGE: float = 1.2
const STRIKE_FRAMES: int = 20

@export var mode: Mode = Mode.CHASE
@export var speed: float = 3.0
@export var stop_at: float = 1.0
@export var landed: int = 0

var frames: int = 0
# The same strikes as a float, then counters that break one rule each.
var tally: float = 0.0
var falling: int = 1000
var negative: int = -1
var fractional: float = 0.5
var label: String = "3"

@onready var agent: NavigationAgent3D = $Agent
@onready var goal: Node3D = $"../Goal"


func _ready() -> void:
\tagent.target_position = goal.global_position + (Vector3(-4, 0, 0) if mode == Mode.WRONG else Vector3.ZERO)


func _physics_process(_delta: float) -> void:
\tframes += 1
\tfalling -= 1
\tif frames < 5:
\t\treturn
\tvar next: Vector3 = agent.get_next_path_position()
\tnext.y = 0.0
\tvar flat: Vector3 = goal.global_position - global_position
\tflat.y = 0.0
\tvelocity = Vector3.ZERO
\tif mode != Mode.STALL and flat.length() > stop_at:
\t\tvar step: Vector3 = next - global_position
\t\tstep.y = 0.0
\t\tif step.length() > 0.001:
\t\t\tvelocity = step.normalized() * speed
\tmove_and_slide()
\tif frames % STRIKE_FRAMES == 0 and flat.length() <= STRIKE_RANGE:
\t\t_strike()


func _strike() -> void:
\tvar lift: Vector3 = Vector3(0.0, 0.5, 0.0)
\tvar query: PhysicsRayQueryParameters3D = PhysicsRayQueryParameters3D.create(global_position + lift, goal.global_position + lift)
\tquery.exclude = [get_rid()]
\tif get_world_3d().direct_space_state.intersect_ray(query).is_empty():
\t\tlanded += 1
\t\ttally += 1.0
"""

AT = "Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, {}, 0, {})"
HEAD = ('[ext_resource type="Script" path="res://actor.gd" id="1_actor"]\n\n'
        '[sub_resource type="NavigationMesh" id="nav"]\n'
        "vertices = PackedVector3Array(-8, 0, -2, -8, 0, 2, 8, 0, 2, 8, 0, -2)\n"
        "polygons = [PackedInt32Array(0, 1, 2, 3)]\n\n"
        '[sub_resource type="BoxShape3D" id="floor"]\nsize = Vector3(16, 1, 4)\n\n'
        '[sub_resource type="BoxShape3D" id="wall"]\nsize = Vector3(16, 2, 1)\n\n'
        '[sub_resource type="BoxShape3D" id="cover"]\nsize = Vector3(0.2, 2, 1)\n\n'
        '[sub_resource type="CapsuleShape3D" id="body"]\nradius = 0.3\nheight = 1.0\n\n'
        '[node name="Arena" type="Node3D"]\n\n'
        '[node name="Region" type="NavigationRegion3D" parent="."]\nnavigation_mesh = SubResource("nav")\n\n'
        '[node name="Floor" type="StaticBody3D" parent="."]\ntransform = Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, 0, -0.5, 0)\n\n'
        '[node name="Shape" type="CollisionShape3D" parent="Floor"]\nshape = SubResource("floor")\n\n'
        '[node name="Goal" type="Node3D" parent="."]\ntransform = Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, 6, 0, 0)\n\n')
# A 1 m corridor: the walls' inner faces sit at z = -0.5 and 0.5.
WALLS = "".join(f'[node name="{n}" type="StaticBody3D" parent="."]\ntransform = {AT.format(0, z)}\n\n'
                f'[node name="Shape" type="CollisionShape3D" parent="{n}"]\nshape = SubResource("wall")\n\n'
                for n, z in (("WallA", -1), ("WallB", 1)))

# Between the goal and an actor standing 1 m away from it.
COVER = (f'[node name="Cover" type="StaticBody3D" parent="."]\ntransform = {AT.format(5.6, 0)}\n\n'
         '[node name="Shape" type="CollisionShape3D" parent="Cover"]\nshape = SubResource("cover")\n\n')

# scene: {actor: (x, mode, hits already landed)}. "covered" also gets COVER.
SCENES = {
    "clean": {"Runner": (-4, 0, 0)},
    "stalled": {"Runner": (-4, 1, 0)},
    "blocked": {"Leader": (1, 1, 0), "Follower": (-4, 0, 0)},
    "wrong": {"Runner": (-4, 2, 0)},
    "pair": {"Leader": (-3, 0, 0), "Follower": (-4, 0, 0)},
    "close": {"Runner": (5.2, 0, 0)},
    "covered": {"Runner": (-4, 0, 2)},
}


def _scene(actors: dict, extra: str = "") -> str:
    text = f"[gd_scene load_steps=7 format=3]\n\n{HEAD}{WALLS}{extra}"
    for name, (x, mode, landed) in actors.items():
        text += (f'[node name="{name}" type="CharacterBody3D" parent="."]\ntransform = {AT.format(x, 0)}\n'
                 f'script = ExtResource("1_actor")\nmode = {mode}\nlanded = {landed}\n\n'
                 f'[node name="Shape" type="CollisionShape3D" parent="{name}"]\n'
                 'transform = Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0.5, 0)\nshape = SubResource("body")\n\n')
        text += f'[node name="Agent" type="NavigationAgent3D" parent="{name}"]\n\n'
    return text


AT_TIMES = [1, 2, 3, 4, 4.5]
STATUSES = {"passed", "failed", "incomplete"}


def _nodes(actors: list[dict]) -> list[str]:
    return ["Goal"] + [p for a in actors for p in (a["body"], a["agent"])]


def _probes(actors: list[dict], hits: str = "landed", at=AT_TIMES) -> list[dict]:
    return [{"path": f"{a['body']}:{hits}", "at": list(at)} for a in actors]


def check_pursuit(cfg: rah_build.Config, tmp: Path) -> None:
    project = fresh_fixture(tmp, "pursuit-project")
    for old in project.glob("main.*"):
        old.unlink()
    files = {"project.godot": PROJECT, "actor.gd": ACTOR}
    files.update({f"{name}.tscn": _scene(actors, COVER if name == "covered" else "") for name, actors in SCENES.items()})
    for name, text in files.items():
        (project / name).write_text(text, encoding="utf-8", newline="\n")
    client = start_client(cfg, project, tmp / "pursuit-data", "pursuit")

    def args(scene, actors, *, reach=1.5, at=AT_TIMES, physics_at=None, stuck=0.2, nodes=None,
             hits=None, probes=None):
        request = {"scene": f"res://{scene}.tscn", "duration": 5,
                   "motion_3d": {"at": at, "nodes": nodes or _nodes(actors)},
                   "checks_3d": {"pursuit": {"target": "Goal", "reach": reach, "actors": actors}}}
        if stuck is not None:
            request["motion_3d"]["stuck_distance"] = stuck
        if physics_at is not None:
            request["physics_3d"] = {"at": physics_at, "nodes": [a["body"] for a in actors]}
        if hits is not None:
            request["checks_3d"]["pursuit"]["hits"] = hits
        if probes is not None:
            request["probes"] = probes
        return request

    def play(scene, actors, **opt):
        data = addons_call(client, "game_run", args(scene, actors, **opt))
        addons_require(data.get("exit_code") == 0 and not data.get("errors") and not data.get("warnings"),
                       f"pursuit {scene} run failed")
        checks = data.get("checks_3d")
        addons_require(isinstance(checks, dict) and isinstance(checks.get("passed"), bool)
                       and isinstance(checks.get("pursuit"), dict), f"pursuit {scene}: checks_3d malformed")
        pursuit = checks["pursuit"]
        findings = pursuit.get("findings")
        addons_require(pursuit.get("status") in STATUSES and isinstance(findings, list)
                       and checks["passed"] is (pursuit["status"] == "passed"), f"pursuit {scene}: status malformed")
        frames = {round(t * 60) for t in AT_TIMES}
        for f in findings:
            addons_require(isinstance(f, dict) and all(isinstance(f.get(k), str) and f[k] for k in ("code", "node", "message"))
                           and type(f.get("frame")) is int and f["frame"] in frames, f"pursuit {scene}: finding malformed")
        return pursuit, data

    def run(scene, actors, **opt):
        return play(scene, actors, **opt)[0]

    def counts(data, path):
        """The raw counter at each motion frame."""
        rows = {r["frame"]: r["values"] for r in data["probes"]}
        return [rows.get(round(t * 60), {}).get(path) for t in AT_TIMES]

    def expect(what, pursuit, status, *findings):
        """The status and every finding as (code, node, frame), with nothing left over."""
        got = [(f["code"], f["node"], f["frame"]) for f in pursuit["findings"]]
        addons_require(pursuit["status"] == status and got == list(findings), f"pursuit {what} differs " + repr(pursuit)[:350])

    def has(pursuit, code, actor):
        return any(f["code"] == code and f["node"] in (actor["body"], actor["agent"]) for f in pursuit["findings"])

    runner = {"body": "Runner", "agent": "Runner/Agent"}
    leader = {"body": "Leader", "agent": "Leader/Agent"}
    follower = {"body": "Follower", "agent": "Follower/Agent"}
    try:
        initialize(client)

        # Reaches by about 2.8 s, then stands 1 m from the goal: standing still in range is no stall.
        clean = run("clean", [runner])
        addons_require(clean["status"] == "passed" and clean["findings"] == [], "clean pursuit did not pass " + repr(clean)[:350])

        paired = run("pair", [leader, follower], reach=2, physics_at=list(reversed(AT_TIMES)))
        addons_require(paired["status"] == "passed", "in-range pair was flagged " + repr(paired)[:350])
        wrong = run("wrong", [runner])
        addons_require(wrong["status"] == "incomplete" and has(wrong, "wrong_target", runner), "unrelated route accepted")

        stalled = run("stalled", [runner])
        addons_require(stalled["status"] == "failed" and has(stalled, "stalled", runner), "stalled follower not reported " + repr(stalled)[:350])

        # Follower is held by real contact 5.4 m from the goal for the whole run.
        blocked = run("blocked", [leader, follower], physics_at=AT_TIMES)
        addons_require(blocked["status"] == "failed" and has(blocked, "teammate_blocked", follower)
                       and not has(blocked, "stalled", follower), "teammate obstruction not reported " + repr(blocked)[:350])

        # An approach that lands hits passes. Cover leaves the approach intact and stops the hits.
        first, last = round(AT_TIMES[0] * 60), round(AT_TIMES[-1] * 60)
        pursuit, data = play("clean", [runner], hits="landed", probes=_probes([runner]))
        seen = counts(data, "Runner:landed")
        addons_require(seen[0] == 0 and seen[-1] > 0, "clean runner hits differ " + repr(seen))
        expect("hits on a clear approach", pursuit, "passed")
        expect("covered approach without hits", run("covered", [runner]), "passed")
        pursuit, data = play("covered", [runner], hits="landed", probes=_probes([runner]))
        addons_require(counts(data, "Runner:landed") == [2] * len(AT_TIMES), "cover did not stop the hits")
        expect("hits behind cover", pursuit, "failed", ("no_hits", "Runner", last))

        # Starting in reach counts as evidence only when hits are counted.
        expect("start in reach without hits", run("close", [runner]), "incomplete", ("started_in_reach", "Runner", first))
        # A float property holding whole numbers counts too.
        for name in ("landed", "tally"):
            pursuit, data = play("close", [runner], hits=name, probes=_probes([runner], name))
            seen = counts(data, "Runner:" + name)
            addons_require(None not in seen and seen[-1] > seen[0], f"close runner {name} differs " + repr(seen))
            expect(f"start in reach with {name}", pursuit, "passed")

        # Out of reach at the deadline keeps its own finding.
        expect("stalled with hits", run("stalled", [runner], hits="landed", probes=_probes([runner])),
               "failed", ("stalled", "Runner", last))
        expect("stalled without counter evidence", run("stalled", [runner], hits="landed"),
               "failed", ("invalid_hits", "Runner", first), ("stalled", "Runner", last))

        # Every actor needs its own hits. The follower waits in reach behind the leader, too far to strike.
        pair = [leader, follower]
        pursuit, data = play("pair", pair, reach=2, physics_at=AT_TIMES, hits="landed", probes=_probes(pair))
        addons_require(counts(data, "Leader:landed")[-1] > 0 and counts(data, "Follower:landed") == [0] * len(AT_TIMES),
                       "pair hits differ")
        expect("pair with one attacker", pursuit, "failed", ("no_hits", "Follower", last))

        # A counter that is missing or breaks a rule is incomplete evidence at the first bad sample.
        expect("unprobed follower", run("pair", pair, reach=2, physics_at=AT_TIMES, hits="landed", probes=_probes([leader])),
               "incomplete", ("invalid_hits", "Follower", first))
        expect("hits without probes", run("close", [runner], hits="landed"), "incomplete", ("invalid_hits", "Runner", first))
        expect("probe with a gap", run("close", [runner], hits="landed", probes=_probes([runner], at=[1, 2, 4, 4.5])),
               "incomplete", ("invalid_hits", "Runner", 180))
        for name, frame in (("negative", first), ("fractional", first), ("label", first), ("falling", 120)):
            expect(name + " counter", run("close", [runner], hits=name, probes=_probes([runner], name)),
                   "incomplete", ("invalid_hits", "Runner", frame))

        def refuse(label, request, *, schema=False):
            reply = client.request("tools/call", {"name": "game_run", "arguments": request})
            code = reply.get("error", {}).get("code") if schema else protocol_error_code(reply.get("result", {}))
            addons_require(code == (-32602 if schema else "bad_argument"), f"pursuit accepted {label} or returned the wrong error")

        refuse("decorative carrier", args("clean", [{"body": "Runner", "agent": "Runner/Ghost/Agent"}]))
        refuse("too few frames", args("clean", [runner], at=[1, 4]))
        refuse("node missing", args("clean", [runner], nodes=["Goal", "Runner"]))
        refuse("zero reach", args("clean", [runner], reach=0))
        refuse("no stuck_distance", args("clean", [runner], stuck=None))
        duplicate = args("blocked", [leader, follower], physics_at=AT_TIMES)
        duplicate["checks_3d"]["pursuit"]["actors"] = [follower, follower]
        refuse("duplicate", duplicate)
        refuse("invalid actor", args("clean", [{"body": "Runner"}], nodes=["Goal", "Runner"]), schema=True)
        for name in ("", " ", "3rd", "two words", "landed:x", "Runner:landed", "Runner.landed", "Runner/landed"):
            refuse(f"hits property {name!r}", args("clean", [runner], hits=name, probes=_probes([runner])))
        refuse("numeric hits", args("clean", [runner], hits=3, probes=_probes([runner])), schema=True)
        three = [leader, follower, runner]
        refuse("three actors", args("blocked", three, physics_at=AT_TIMES))
        refuse("two without physics", args("blocked", [leader, follower]))
        refuse("mismatched physics", args("blocked", [leader, follower], physics_at=[1, 2, 3, 4]))
        no_motion = args("clean", [runner])
        del no_motion["motion_3d"]
        refuse("no motion", no_motion)
    finally:
        client.close()
