"""M10.4b. game_run physics_3d ray regression coverage for the MCP gate.

Runs a temporary 3D physics fixture headless. Rays are cast along fixed lanes against unit boxes:
nearest hit with world position and normal, a rotated body, a nested body, a second shape index,
collision masks including bit 32 and zero, body/area filtering, exclusions, unresolvable
exclusions, a body that moves away between sampled frames, a game that quits early, and argument
refusals that touch nothing. Expected values are hand-computed from the fixture geometry below.
Body contacts and overlaps are covered by a separate gate.
"""
from __future__ import annotations

import math
from pathlib import Path

import rah_build

from .addons import addons_call, addons_require
from .common import fresh_fixture, initialize, start_client

BIT32 = 2147483648
ALL = 4294967295

PROJECT = """config_version=5

[application]

config/name="RAH Physics Rays Fixture"
run/main_scene="res://rays.tscn"
config/features=PackedStringArray("4.4")

[rendering]

renderer/rendering_method="gl_compatibility"
"""

# Mover leaves its lane at physics frame 15.
MOVER = """extends StaticBody3D

var frames := 0

func _physics_process(_delta: float) -> void:
\tframes += 1
\tif frames == 15:
\t\tposition = Vector3(50, -5, -3)
"""

# The whole game ends at physics frame 20.
QUITTER = """extends Node3D

var frames := 0

func _physics_process(_delta: float) -> void:
\tframes += 1
\tif frames == 20:
\t\tget_tree().quit()
"""

AT = "Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, {}, {}, {})"
S = math.sqrt(0.5)
TILT = f"Transform3D({S:.8f}, 0, {S:.8f}, 0, 1, 0, {-S:.8f}, 0, {S:.8f}, 20, 0, -3)"


def _shape(parent: str, name: str = "Shape", z: float = 0) -> str:
    return (f'[node name="{name}" type="CollisionShape3D" parent="{parent}"]\n'
            f'transform = {AT.format(0, 0, z)}\nshape = SubResource("box")\n\n')


def _body(name: str, x: float, y: float, z: float, kind: str = "StaticBody3D", parent: str = ".",
          extra: str = "", transform: str | None = None, shapes: bool = True) -> str:
    path = name if parent == "." else f"{parent}/{name}"
    return (f'[node name="{name}" type="{kind}" parent="{parent}"]\n'
            f'transform = {transform or AT.format(x, y, z)}\n{extra}\n' + (_shape(path) if shapes else ""))


def _scene(script: str | None) -> str:
    text = "[gd_scene load_steps=3 format=3]\n\n"
    if script:
        text += f'[ext_resource type="Script" path="res://{script}" id="1_root"]\n\n'
    text += '[ext_resource type="Script" path="res://mover.gd" id="2_mover"]\n\n'
    text += '[sub_resource type="BoxShape3D" id="box"]\n\n[node name="Rays" type="Node3D"]\n'
    text += ('script = ExtResource("1_root")\n\n' if script else "\n")
    text += _body("Near", 0, 0, -3) + _body("Far", 0, 0, -6)
    text += _body("High", 5, 0, -3, extra=f"collision_layer = {BIT32}\ncollision_mask = 3\n")
    text += _body("Zone", -5, 0, -3, kind="Area3D") + _body("Behind", -5, 0, -6)
    text += _body("Twin", 10, 0, 0, shapes=False) + _shape("Twin", "A", -3) + _shape("Twin", "B", -6)
    text += _body("Tilt", 0, 0, 0, transform=TILT)
    text += f'[node name="Group" type="Node3D" parent="."]\ntransform = {AT.format(0, 5, 0)}\n\n'
    text += _body("Nested", 0, 0, -3, parent="Group")
    text += _body("Mover", 0, -5, -3, extra='script = ExtResource("2_mover")\n')
    text += '[node name="Marker" type="Node3D" parent="."]\n'
    text += '[node name="Separate" type="SubViewport" parent="."]\nown_world_3d = true\n\n'
    text += _body("PrivateBox", 0, 0, -1, parent="Separate")
    return text


def _lane(x: float, y: float = 0, **extra) -> dict:
    return {"from": [x, y, 0], "to": [x, y, -10], **extra}


def _vec(got, want, eps=2e-3):
    return (isinstance(got, list) and len(got) == 3
            and all(isinstance(g, (int, float)) and abs(g - w) <= eps for g, w in zip(got, want)))


HIT_KEYS = {"status", "collider", "position", "normal", "shape", "collision_layer", "collision_mask"}


def _hit(ray, collider, position, normal=(0, 0, 1), shape=0, layer=1, mask=1, what="ray"):
    addons_require(isinstance(ray, dict) and ray.get("status") == "hit" and set(ray) == HIT_KEYS, what + ": not a hit row")
    addons_require(ray["collider"] == collider, f"{what}: collider differs")
    addons_require(_vec(ray["position"], position) and _vec(ray["normal"], normal), f"{what}: position or normal differs")
    addons_require(type(ray["shape"]) is int and ray["shape"] == shape, f"{what}: shape index differs")
    addons_require(ray["collision_layer"] == layer and ray["collision_mask"] == mask, f"{what}: layers differ")


def _miss(ray, what="ray"):
    addons_require(ray == {"status": "miss"}, what + ": not a bare miss")


# One lane per case; expectations follow in the same order.
MAIN_RAYS = [
    _lane(0), _lane(0, exclude=["Near"]), _lane(0, exclude=["Near", "Far"]),
    {"from": [0, 0, 0], "to": [0, 0, -2]}, _lane(30),
    _lane(5), _lane(5, collision_mask=BIT32), _lane(5, collision_mask=1), _lane(5, collision_mask=0),
    _lane(5, collision_mask=ALL),
    _lane(-5), _lane(-5, areas=True), _lane(-5, areas=True, bodies=False), _lane(-5, areas=True, exclude=["Zone"]),
    {"from": [10, 0, -10], "to": [10, 0, 0]}, _lane(20.2),
]
EXTRA_RAYS = [
    _lane(0, 5), _lane(0, -5), _lane(0, exclude=["Missing"]), _lane(0, exclude=["Marker"]),
    _lane(0, exclude=["Near", "Group/Gone"]), _lane(0, collision_mask=2), _lane(10), _lane(0, exclude=["Group/Nested"]), _lane(0, exclude=["Separate/PrivateBox"]),
]


def check_physics_rays(cfg: rah_build.Config, tmp: Path) -> None:
    from .protocol import protocol_error_code, protocol_snapshot

    project = fresh_fixture(tmp, "physics-rays-project")
    for old in project.glob("main.*"):
        old.unlink()
    files = {"project.godot": PROJECT, "mover.gd": MOVER, "quitter.gd": QUITTER,
             "rays.tscn": _scene(None), "quit.tscn": _scene("quitter.gd")}
    for name, text in files.items():
        (project / name).write_text(text, encoding="utf-8", newline="\n")
    client = start_client(cfg, project, tmp / "physics-rays-data", "physics-rays")

    def run(physics, scene="res://rays.tscn", **extra):
        data = addons_call(client, "game_run", dict(scene=scene, duration=1, physics_3d=physics, **extra))
        addons_require(data.get("exit_code") == 0 and not data.get("errors") and not data.get("warnings"),
                       "physics_3d run failed")
        rows = data.get("physics_3d")
        addons_require(isinstance(rows, list), "game_run lacks physics_3d")
        for row in rows:
            addons_require(isinstance(row, dict) and row.get("status") == "ok" and type(row.get("frame")) is int
                           and isinstance(row.get("t"), (int, float)) and abs(row["t"] - row["frame"] / 60) < 1e-6
                           and isinstance(row.get("objects"), list) and isinstance(row.get("rays"), list),
                           "physics_3d row malformed")
        return rows, data

    def refused(physics, **extra):
        reply = client.request("tools/call", {"name": "game_run", "arguments": dict(
            scene="res://rays.tscn", duration=1, physics_3d=physics, **extra)})
        return reply.get("error", {}).get("code") or protocol_error_code(reply.get("result", {}))

    try:
        initialize(client)
        root = Path(addons_call(client, "host_info")["project"]["path"])
        tools = client.request("tools/list")["result"]["tools"]
        schema = next(t["inputSchema"] for t in tools if t["name"] == "game_run")["properties"]["physics_3d"]
        addons_require(schema.get("required") == ["at"] and set(schema["properties"]) == {"at", "nodes", "rays"}
                       and schema.get("additionalProperties") is False, "physics_3d schema differs")
        ray_schema = schema["properties"]["rays"].get("items", {})
        addons_require(set(ray_schema.get("properties", {})) == {"from", "to", "collision_mask", "bodies", "areas", "exclude"}
                       and sorted(ray_schema.get("required", [])) == ["from", "to"]
                       and ray_schema.get("additionalProperties") is False, "physics_3d ray schema differs")

        # Static cases give the same answer at every sampled frame; rays alone are enough.
        rows, _ = run({"at": [0, 0.5, 1], "rays": MAIN_RAYS})
        addons_require([r["frame"] for r in rows] == [0, 30, 60], "physics_3d frames differ")
        for row in rows:
            rays = row["rays"]
            addons_require(row["objects"] == [] and len(rays) == len(MAIN_RAYS), "physics_3d ray rows differ from request")
            _hit(rays[0], "Near", [0, 0, -2.5], what="nearest hit")
            _hit(rays[1], "Far", [0, 0, -5.5], what="excluded nearest")
            _miss(rays[2], "both excluded")
            _miss(rays[3], "short ray")
            _miss(rays[4], "empty lane")
            high = dict(layer=BIT32, mask=3)
            _hit(rays[5], "High", [5, 0, -2.5], what="default mask on bit 32", **high)
            _hit(rays[6], "High", [5, 0, -2.5], what="bit 32 mask", **high)
            _miss(rays[7], "mask 1 against bit 32")
            _miss(rays[8], "zero mask")
            _hit(rays[9], "High", [5, 0, -2.5], what="explicit full mask", **high)
            _hit(rays[10], "Behind", [-5, 0, -5.5], what="areas off by default")
            _hit(rays[11], "Zone", [-5, 0, -2.5], what="areas on")
            _hit(rays[12], "Zone", [-5, 0, -2.5], what="areas only")
            _hit(rays[13], "Behind", [-5, 0, -5.5], what="excluded area")
            _hit(rays[14], "Twin", [10, 0, -6.5], normal=(0, 0, -1), shape=1, what="second shape from behind")
            # Rotated 45 degrees about Y: the face plane is S*(x-20) + S*(z+3) = 0.5 at x = 20.2.
            _hit(rays[15], "Tilt", [20.2, 0, -3 + 0.5 / S - 0.2], normal=(S, 0, S), what="rotated body")

        rows, _ = run({"at": [0, 0.5, 1], "nodes": ["Near"], "rays": EXTRA_RAYS})
        addons_require([r["frame"] for r in rows] == [0, 30, 60], "physics_3d frames differ with nodes")
        for row in rows:
            rays = row["rays"]
            addons_require(len(row["objects"]) == 1 and row["objects"][0].get("node") == "Near"
                           and row["objects"][0].get("status") == "ok" and len(rays) == len(EXTRA_RAYS),
                           "physics_3d nodes with rays differ from request")
            _hit(rays[0], "Group/Nested", [0, 5, -2.5], what="nested body world position")
            if row["frame"] == 0:
                _hit(rays[1], "Mover", [0, -5, -2.5], what="moving body before it moves")
            else:
                _miss(rays[1], "moving body after it moved")
            for ray, path in ((rays[2], "Missing"), (rays[3], "Marker"), (rays[4], "Group/Gone"),
                              (rays[8], "Separate/PrivateBox")):
                addons_require(ray.get("status") == "invalid_exclude" and ray.get("exclude") == path
                               and not (HIT_KEYS - {"status"}) & ray.keys(), "unresolvable exclusion not reported")
            _miss(rays[5], "mask 2 against layer 1")
            _hit(rays[6], "Twin", [10, 0, -2.5], what="first shape")
            _hit(rays[7], "Near", [0, 0, -2.5], what="unrelated exclusion")

        # A single late frame, and the limits themselves are accepted.
        rows, _ = run({"at": [1], "rays": [_lane(0, exclude=["Near"] + [f"Gone{i}" for i in range(15)])] + [_lane(0)] * 15})
        addons_require(len(rows) == 1 and rows[0]["frame"] == 60 and len(rows[0]["rays"]) == 16
                       and rows[0]["rays"][0].get("status") == "invalid_exclude", "physics_3d limits not accepted")
        rows, _ = run({"at": [i / 8 for i in range(1, 9)], "rays": [_lane(0)]})
        addons_require(len(rows) == 8 and rows[-1]["frame"] == 60, "eight physics_3d frames not accepted")

        # Nothing is reported unless asked for; view_3d runs alongside.
        data = addons_call(client, "game_run", {"scene": "res://rays.tscn", "duration": 1})
        addons_require(data.get("exit_code") == 0 and "physics_3d" not in data, "physics_3d reported when omitted")
        rows, data = run({"at": [0.5], "rays": [_lane(0)]}, view_3d={"at": [0.25, 0.5], "points": [[1, 1]]})
        views = data.get("views_3d")
        addons_require(len(rows) == 1 and rows[0]["frame"] == 30 and isinstance(views, list)
                       and [v.get("frame") for v in views] == [15, 30]
                       and all(v.get("status") == "no_camera" for v in views), "physics_3d with view_3d differs")
        _hit(rows[0]["rays"][0], "Near", [0, 0, -2.5], what="ray alongside view_3d")

        # The game quits at frame 20: only frames that ran are reported.
        data = addons_call(client, "game_run", {"scene": "res://quit.tscn", "duration": 1,
                                                "physics_3d": {"at": [0.1, 20 / 60, 1], "rays": [_lane(0)]}})
        rows = data.get("physics_3d")
        addons_require(isinstance(rows, list) and [r["frame"] for r in rows] == [6, 20]
                       and data.get("frames") == 20 and not data.get("errors"),
                       "physics_3d after an early end differs")
        _hit(rows[0]["rays"][0], "Near", [0, 0, -2.5], what="ray before early end")

        before = protocol_snapshot(root)
        one = [_lane(0)]
        bad = [
            {"at": [], "rays": one}, {"at": [0, 1]}, {"at": [0, 1], "nodes": [], "rays": []},
            {"at": [0, 0.1, 0.2, 0.3, 0.4, 0.5, 0.6, 0.7, 1], "rays": one},
            {"at": [0, 0.001, 1], "rays": one}, {"at": [0, 2], "rays": one}, {"at": [-1, 1], "rays": one},
            {"at": ["0"], "rays": one},
            {"at": [1], "rays": [_lane(0)] * 17}, {"at": [1], "nodes": [f"N{i}" for i in range(17)]},
            {"at": [1], "rays": [_lane(0, exclude=[f"N{i}" for i in range(17)])]},
            {"at": [1], "rays": [{"from": [1, 2, 3], "to": [1, 2, 3]}]},
            {"at": [1], "rays": [{"from": [0, 0], "to": [0, 0, -1]}]},
            {"at": [1], "rays": [{"from": [0, 0, 0], "to": [0, 0, -1, 0]}]},
            {"at": [1], "rays": [{"from": [0, 0, "0"], "to": [0, 0, -1]}]},
            {"at": [1], "rays": [{"from": [0, 0, 0]}]}, {"at": [1], "rays": [{"to": [0, 0, -1]}]},
            {"at": [1], "rays": [_lane(0, bodies=False)]}, {"at": [1], "rays": [_lane(0, bodies=False, areas=False)]},
            {"at": [1], "rays": [_lane(0, collision_mask=-1)]}, {"at": [1], "rays": [_lane(0, collision_mask=ALL + 1)]},
            {"at": [1], "rays": [_lane(0, collision_mask=1.5)]}, {"at": [1], "rays": [_lane(0, collision_mask="1")]},
            {"at": [1], "rays": [_lane(0, bodies=1)]},
            {"at": [1], "rays": [_lane(0, exclude=["/Rays/Near"])]}, {"at": [1], "rays": [_lane(0, exclude=["Group/../Near"])]},
            {"at": [1], "rays": [_lane(0, exclude=[""])]}, {"at": [1], "rays": [_lane(0, exclude=["%Near"])]},
            {"at": [1], "rays": [_lane(0, exclude=["Near:position"])]}, {"at": [1], "rays": [_lane(0, exclude="Near")]},
            {"at": [1], "rays": [_lane(0, extra=1)]}, {"at": [1], "rays": one, "nodes": ["/Rays/Near"]},
        ]
        for physics in bad:
            addons_require(refused(physics) in (-32602, "bad_argument"), "physics_3d argument not refused: " + repr(physics)[:80])
        for extra in ({"interactive": "start"}, {"instances": ["a", "b"]}):
            addons_require(refused({"at": [0, 1], "rays": one}, **extra) == "bad_argument",
                           "physics_3d accepted outside a single noninteractive run")
        addons_require(refused({"at": [0, 1], "rays": one, "extra": 1}) == -32602, "unknown physics_3d key not refused")
        addons_require(protocol_snapshot(root) == before, "physics_3d refusals changed the project")
    finally:
        client.close()
