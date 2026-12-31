"""M10.4b. game_run physics_3d regression coverage for the MCP gate.

Runs a temporary playtest fixture headless (data mode) and reads native 3D physics state at
chosen times: a non-sleeping RigidBody3D sphere falling onto a static floor, a CharacterBody3D
driven by move_and_slide into a wall, Area3D body and area overlap transitions, a runtime
collision_layer/mask change to zero, monitoring disabled at runtime, reporting switched off with
max_contacts_reported = 0, and missing or non-collision nodes. Rays, schema and refusals are
covered elsewhere. Expected values are hand-computed from the fixture geometry below.
"""
from __future__ import annotations

from pathlib import Path

import rah_build

from .addons import addons_call, addons_require
from .common import fresh_fixture, initialize, start_client

PROJECT = """config_version=5

[application]

config/name="RAH Physics 3D Fixture"
run/main_scene="res://main.tscn"
config/features=PackedStringArray("4.4")

[physics]

common/physics_ticks_per_second=60
3d/default_gravity=9.8

[rendering]

renderer/rendering_method="gl_compatibility"
"""

# At physics frame 30 (t = 0.5): Probe enters Zone, Blind drops to layer/mask 0, Muted stops monitoring.
WORLD = """extends Node3D

var frames := 0

func _physics_process(_delta: float) -> void:
\tframes += 1
\tif frames == 30:
\t\t$Probe.position = Vector3(1, 0.6, 0)
\t\t$Blind.collision_layer = 0
\t\t$Blind.collision_mask = 0
\t\t$Muted.set_deferred("monitoring", false)
"""

MOVER = """extends CharacterBody3D

func _physics_process(_delta: float) -> void:
\tvelocity = Vector3(3, 0, 0)
\tmove_and_slide()
"""


def _at(x: float, y: float, z: float) -> str:
    return f"transform = Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, {x}, {y}, {z})\n"


def _body(name: str, kind: str, pos: tuple, shape: str, extra: str = "") -> str:
    return (f'[node name="{name}" type="{kind}" parent="."]\n{_at(*pos)}{extra}\n'
            f'[node name="Shape" type="CollisionShape3D" parent="{name}"]\nshape = SubResource("{shape}")\n\n')


SCENE = ('[gd_scene load_steps=8 format=3]\n\n'
         '[ext_resource type="Script" path="res://world.gd" id="1_world"]\n\n'
         '[ext_resource type="Script" path="res://mover.gd" id="2_mover"]\n\n'
         '[sub_resource type="BoxShape3D" id="floor"]\nsize = Vector3(30, 1, 30)\n\n'
         '[sub_resource type="SphereShape3D" id="ball"]\nradius = 0.5\n\n'
         '[sub_resource type="BoxShape3D" id="unit"]\n\n'
         '[sub_resource type="BoxShape3D" id="zone"]\nsize = Vector3(3, 1, 3)\n\n'
         '[sub_resource type="BoxShape3D" id="small"]\nsize = Vector3(0.4, 0.4, 0.4)\n\n'
         '[node name="World" type="Node3D"]\nscript = ExtResource("1_world")\n\n'
         # Floor top at y = 0.5; the ball (radius 0.5) settles with its centre at y = 1.
         + _body("Floor", "StaticBody3D", (0, 0, 0), "floor")
         + _body("Ball", "RigidBody3D", (0, 3, 0), "ball",
                 "collision_layer = 5\ncan_sleep = false\ncontact_monitor = true\nmax_contacts_reported = 4\n")
         + _body("Quiet", "RigidBody3D", (-8, 1, -8), "ball", "can_sleep = false\ncontact_monitor = true\n")
         # Mover floats at y = 3 and slides +x at 3 m/s; Wall's face is at x = 3.5, reached at t = 1.
         + _body("Mover", "CharacterBody3D", (0, 3, 6), "unit", 'script = ExtResource("2_mover")\n')
         + _body("Wall", "StaticBody3D", (4, 3, 6), "unit")
         + _body("Capped", "RigidBody3D", (-5, 1, 5), "ball", "can_sleep = false\nmax_contacts_reported = 1\n")
         + _body("Crowd", "Area3D", (30, 0, 0), "zone")
         + "".join(_body(f"Item{i:02}", "StaticBody3D", (30, 0, 0), "small") for i in reversed(range(17)))
         + _body("Zone", "Area3D", (0, 0.5, 0), "zone")
         + _body("Probe", "Area3D", (12, 0.6, 0), "small")
         + _body("Blind", "Area3D", (-8, 0.5, 8), "zone")
         + _body("Muted", "Area3D", (8, 0.5, -8), "zone")
         + '[node name="Marker" type="Node3D" parent="."]\n')

NODES = ["Ball", "Quiet", "Mover", "Floor", "Zone", "Probe", "Blind", "Muted", "Marker", "Missing", "Capped", "Crowd"]
EPS = 0.05


def _vec(v, want, eps=EPS):
    return (isinstance(v, list) and len(v) == 3
            and all(isinstance(a, (int, float)) and abs(a - b) <= eps for a, b in zip(v, want)))


def _contacts(obj, collider, normal, position, axes):
    """All contacts hit `collider`; normal matches; position matches on the given axes."""
    contacts = obj.get("contacts")
    addons_require(obj.get("contact_status") == "ok" and isinstance(contacts, list)
                   and obj.get("contact_count") == len(contacts) and contacts,
                   "no contacts reported for " + obj["node"])
    for c in contacts:
        pos = c.get("position")
        addons_require(c.get("collider") == collider and _vec(c.get("normal"), normal, 0.1)
                       and isinstance(pos, list) and len(pos) == 3
                       and all(abs(pos[i] - position[i]) <= 0.1 for i in axes),
                       "contact differs for " + obj["node"])


def _no_contacts(obj):
    addons_require(obj.get("contact_status") == "ok" and obj.get("contacts") == [] and obj.get("contact_count") == 0,
                   "unexpected contacts for " + obj["node"])


def _area(obj, monitoring, bodies, areas):
    addons_require(obj.get("type") == "Area3D" and obj.get("monitoring") is monitoring
                   and obj.get("monitorable") is True, "area flags differ for " + obj["node"])
    if monitoring:
        addons_require(obj.get("overlap_status") == "ok" and obj.get("overlapping_bodies") == bodies
                       and obj.get("overlapping_areas") == areas, "overlaps differ for " + obj["node"])
    else:
        addons_require(obj.get("overlap_status") == "disabled"
                       and not ({"overlapping_bodies", "overlapping_areas"} & obj.keys()),
                       "disabled monitoring still reports overlaps")


def check_physics_3d(cfg: rah_build.Config, tmp: Path) -> None:
    from .protocol import protocol_snapshot

    project = fresh_fixture(tmp, "physics3d-project")
    for old in project.glob("main.*"):
        old.unlink()
    for name, text in {"project.godot": PROJECT, "world.gd": WORLD, "mover.gd": MOVER, "main.tscn": SCENE}.items():
        (project / name).write_text(text, encoding="utf-8", newline="\n")
    client = start_client(cfg, project, tmp / "physics3d-data", "physics3d")
    try:
        initialize(client)
        root = Path(addons_call(client, "host_info")["project"]["path"])
        before = protocol_snapshot(root)
        settings = (root / "project.godot").read_text(encoding="utf-8")

        data = addons_call(client, "game_run", {"scene": "res://main.tscn", "duration": 2,
                                                 "physics_3d": {"at": [0.25, 1.5], "nodes": NODES}})
        addons_require(data.get("exit_code") == 0 and not data.get("errors") and not data.get("warnings"),
                       "physics_3d run failed")
        rows = data.get("physics_3d")
        addons_require(isinstance(rows, list) and len(rows) == 2, "game_run physics_3d row count differs")

        for row, frame, t in zip(rows, (15, 90), (0.25, 1.5)):
            addons_require(row.get("frame") == frame and abs(row.get("t", -1) - t) <= 1e-6
                           and row.get("status") == "ok" and row.get("rays") == [], "physics_3d row header differs")
            objs = row.get("objects")
            addons_require(isinstance(objs, list) and [o.get("node") for o in objs] == NODES,
                           "physics_3d objects differ from request order")
            o = {x["node"]: x for x in objs}
            addons_require(o["Missing"] == {"node": "Missing", "status": "missing"}
                           and o["Marker"] == {"node": "Marker", "status": "not_collision_object", "type": "Node3D"},
                           "missing or non-collision node differs")
            for name, kind in (("Ball", "RigidBody3D"), ("Quiet", "RigidBody3D"), ("Mover", "CharacterBody3D"),
                               ("Floor", "StaticBody3D"), ("Zone", "Area3D"), ("Probe", "Area3D"),
                               ("Blind", "Area3D"), ("Muted", "Area3D")):
                addons_require(o[name].get("status") == "ok" and o[name].get("type") == kind,
                               "physics_3d type differs for " + name)
            addons_require(o["Ball"]["collision_layer"] == 5 and o["Ball"]["collision_mask"] == 1
                           and o["Ball"].get("sleeping") is False and o["Ball"].get("contact_monitor") is True and o["Ball"].get("max_contacts_reported") == 4,
                           "Ball layer, mask or reporting fields differ")
            crowd = o["Crowd"]
            addons_require(crowd["overlapping_bodies_count"] == 17 and crowd["overlapping_bodies_truncated"] is True
                           and crowd["overlapping_bodies"] == [f"Item{i:02}" for i in range(16)],
                           "overlap list was not sorted and capped")
            capped = o["Capped"]
            addons_require(capped["contact_monitor"] is False and capped["contact_count_at_engine_cap"] is True
                           and capped["contact_count"] == 1 and capped["contacts"][0]["collider"] == "Floor"
                           and capped["truncated"] is False, "engine contact cap or monitor setting differs")
            quiet = o["Quiet"]
            addons_require(quiet.get("max_contacts_reported") == 0 and quiet.get("contact_status") == "disabled"
                           and not ({"contacts", "contact_count"} & quiet.keys()), "zero max_contacts_reported not disabled")
            muted_on = frame == 15
            blind = o["Blind"]
            addons_require((blind["collision_layer"], blind["collision_mask"]) == ((1, 1) if muted_on else (0, 0)),
                           "runtime layer/mask change not reported")
            _area(o["Muted"], muted_on, ["Floor"], [])
            if frame == 15:
                # Ball centre ~2.7 (1.5 above the floor), Mover x ~0.75: nothing touches yet.
                _no_contacts(o["Ball"])
                _no_contacts(o["Mover"])
                _area(o["Zone"], True, ["Floor"], [])
                _area(o["Probe"], True, ["Floor"], [])
                _area(blind, True, ["Floor"], [])
            else:
                _contacts(o["Ball"], "Floor", [0, 1, 0], [0, 0.5, 0], (0, 1, 2))
                _contacts(o["Mover"], "Wall", [-1, 0, 0], [3.5, 3, 6], (0,))
                _area(o["Zone"], True, ["Ball", "Floor"], ["Probe"])
                _area(o["Probe"], True, ["Floor"], ["Zone"])
                # Monitoring on with mask 0 is a measured zero, not "disabled".
                _area(blind, True, [], [])

        addons_require(protocol_snapshot(root) == before
                       and (root / "project.godot").read_text(encoding="utf-8") == settings,
                       "physics_3d run changed the project or engine settings")
    finally:
        client.close()
