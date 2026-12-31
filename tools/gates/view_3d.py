"""M10.4a. game_run view_3d regression coverage for the MCP gate.

Runs a temporary playtest fixture headless (data mode). The game's active Camera3D supplies the
view: perspective and orthogonal projections, clipped, behind and offscreen meshes, a hidden
ancestor, a camera cull layer, no camera, missing/not-mesh/empty nodes, center pick hit and miss,
3x3 occlusion rays against static and moving blockers, and argument refusals that touch nothing.
Expected screen values are hand-computed from the fixture geometry below.

M10.8. Opt-in clearance: every visible mesh the near plane actually cuts, requested or not, with
box-only risks, hidden and layer-masked meshes left out, the 16 path cap, opt-out and refusals.

M10.10. With clearance on, each requested in_view mesh also reports bounds_fraction and framing.
A camera that enters a box keeps a clear occlusion estimate and is reported as near_cut.
"""
from __future__ import annotations

import math
from pathlib import Path

import rah_build

from .addons import addons_call, addons_require
from .common import fresh_fixture, initialize, start_client

W, H = 640, 360

PROJECT = """config_version=5

[application]

config/name="RAH View 3D Fixture"
run/main_scene="res://persp.tscn"
config/features=PackedStringArray("4.4")

[display]

window/size/viewport_width=640
window/size/viewport_height=360
window/stretch/mode="viewport"

[rendering]

renderer/rendering_method="gl_compatibility"
"""

# Door blocks Slide until physics frame 15, then moves far away.
DOOR = """extends MeshInstance3D

var frames := 0

func _physics_process(_delta: float) -> void:
\tframes += 1
\tif frames == 15:
\t\tposition = Vector3(50, 2, -4)
"""

BOX = 'Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, {x}, {y}, {z})'


def _box_node(name: str, x: float, y: float, z: float, parent: str = ".", mesh: str = "box", extra: str = "") -> str:
    return (f'[node name="{name}" type="MeshInstance3D" parent="{parent}"]\n'
            f'transform = {BOX.format(x=x, y=y, z=z)}\nmesh = SubResource("{mesh}")\n{extra}\n')


def _scene(camera: str | None, door: bool) -> str:
    head = ('[gd_scene load_steps=5 format=3]\n\n'
            '[ext_resource type="Script" path="res://door.gd" id="1_door"]\n\n'
            '[sub_resource type="BoxMesh" id="box"]\n\n'
            '[sub_resource type="BoxMesh" id="wall"]\nsize = Vector3(1.2, 1.2, 0.2)\n\n'
            '[sub_resource type="BoxMesh" id="half"]\nsize = Vector3(0.64, 1.3, 0.2)\n\n'
            '[node name="View" type="Node3D"]\n\n')
    if camera is not None:
        head += f'[node name="Camera" type="Camera3D" parent="."]\ncurrent = true\ncull_mask = 1048573\n{camera}\n'
    body = _box_node("Target", 0, 0, -6)
    body += _box_node("Behind", 0, 0, 5)
    body += _box_node("Offscreen", 40, 0, -5)
    body += _box_node("Edge", 6.8, 0, -5)
    body += '[node name="Group" type="Node3D" parent="."]\nvisible = false\n\n'
    body += _box_node("Inside", 0, -2, -6, parent="Group")
    body += _box_node("Masked", -2, -2, -6, extra="layers = 2\n")
    body += '[node name="Marker" type="Node3D" parent="."]\n\n'
    body += '[node name="Empty" type="MeshInstance3D" parent="."]\n\n'
    # Shielded is fully behind Wall; Halved has its left half behind HalfWall.
    body += _box_node("Shielded", -3, 0, -8)
    body += _box_node("Wall", -1.5, 0, -4, mesh="wall")
    body += _box_node("Halved", 3, 0, -8)
    body += _box_node("HalfWall", 1.18, 0, -4, mesh="half")
    if door:
        body += _box_node("Slide", 0, 2, -8)
        body += _box_node("Door", 0, 1, -4, mesh="wall", extra='script = ExtResource("1_door")\n')
    return head + body


# Shell encloses the camera until physics frame 15, then sits well ahead of it.
SHELL = DOOR.replace("Vector3(50, 2, -4)", "Vector3(0, 0, -6)")
RISK_NODES = ["Shell", "Rod", "Wall", "Side"]


def _risk_scene(camera: str) -> str:
    """Shell around the camera, Rod through the near plane, Wall filling the frame, Side ordinary."""
    return ('[gd_scene load_steps=5 format=3]\n\n'
            '[ext_resource type="Script" path="res://shell.gd" id="1_shell"]\n\n'
            '[sub_resource type="BoxMesh" id="box"]\n\n'
            '[sub_resource type="BoxMesh" id="rod"]\nsize = Vector3(0.04, 0.04, 0.04)\n\n'
            '[sub_resource type="BoxMesh" id="big"]\nsize = Vector3(120, 80, 0.2)\n\n'
            '[node name="View" type="Node3D"]\n\n'
            f'[node name="Camera" type="Camera3D" parent="."]\ncurrent = true\nfar = 60.0\n{camera}\n'
            + _box_node("Shell", 0, 0, 0, extra='script = ExtResource("1_shell")\n')
            + _box_node("Rod", 0.004, 0, -0.04, mesh="rod")  # Cross near at 0.05, off axis to avoid the face diagonal.
            + _box_node("Wall", 0, 0, -30, mesh="big")
            + _box_node("Side", 3, 0, -6))


# Slab runs along the view axis beside the camera: both faces cross the near plane in view, the
# camera is outside its bounds. Hid and Masked sit on the Rod but must never be reported.
SLAB = '[sub_resource type="BoxMesh" id="slab"]\nsize = Vector3(0.02, 1.2, 1.2)\n\n'
CLEARANCE_KEYS = {"status", "nodes", "count", "truncated"}
CLEARANCE_CAP = 16


def _clearance_scene(extra_rods: int) -> str:
    """Risk scene plus an unrequested Pen/Scrape wall cut, hidden and masked controls, extra rods."""
    text = _risk_scene(PERSP_CAMERA).replace("load_steps=5", "load_steps=6")
    text = text.replace("current = true\n", "current = true\ncull_mask = 1048573\n")
    text = text.replace('[node name="View"', SLAB + '[node name="View"', 1)
    text += '[node name="Pen" type="Node3D" parent="."]\n\n'
    text += _box_node("Scrape", 0.02, 0, -0.3, parent="Pen", mesh="slab")
    text += _box_node("Hid", 0.004, 0, -0.04, mesh="rod", extra="visible = false\n")
    text += _box_node("Masked", 0.004, 0, -0.04, mesh="rod", extra="layers = 2\n")
    return text + "".join(_box_node(f"Rod{i}", 0.004, 0, -0.04, mesh="rod") for i in range(extra_rods))


def _check_clearance(row, want, what, count=None):
    """Exact clearance shape. `want` is the full cutter set; over the cap only a subset is listed."""
    c = row.get("clearance")
    addons_require(isinstance(c, dict) and set(c) == CLEARANCE_KEYS, what + ": clearance keys differ")
    nodes, total = c["nodes"], len(want) if count is None else count
    addons_require(isinstance(nodes, list) and all(type(n) is str for n in nodes) and len(set(nodes)) == len(nodes)
                   and type(c["count"]) is int and type(c["truncated"]) is bool, what + ": clearance field types differ")
    addons_require(c["count"] == total and len(nodes) == min(total, CLEARANCE_CAP)
                   and c["truncated"] is (total > CLEARANCE_CAP), what + ": clearance count or truncation differs")
    addons_require(c["status"] == ("intersecting" if total else "clear"), what + ": clearance status differs")
    addons_require(set(nodes) <= set(want) and (c["truncated"] or sorted(nodes) == sorted(want)),
                   what + ": clearance nodes differ, got " + repr(nodes)[:120])


RISK_KEYS = ("near_clipped", "camera_inside_bounds", "camera_clip_risk")
FRAMING_KEYS = ("bounds_fraction", "framing")

# Crate sits ahead of the camera, encloses it from physics frame 15 with its left face 0.06 from
# the view axis (inside the near rectangle, half width 0.068), then returns at frame 45.
CRATE = """extends MeshInstance3D

var frames := 0

func _physics_process(_delta: float) -> void:
\tframes += 1
\tif frames == 15:
\t\tposition = Vector3(0.44, 0, 0)
\tif frames == 45:
\t\tposition = Vector3(0, 0, -6)
"""
ENTER_NODES = ["Crate", "Subject", "Past", "Gone"]


def _enter_scene() -> str:
    """Subject stays in front of every Crate face. Past is beside the Crate, then behind its left face."""
    return ('[gd_scene load_steps=4 format=3]\n\n'
            '[ext_resource type="Script" path="res://crate.gd" id="1_crate"]\n\n'
            '[sub_resource type="BoxMesh" id="box"]\n\n'
            '[sub_resource type="BoxMesh" id="rod"]\nsize = Vector3(0.04, 0.04, 0.04)\n\n'
            '[node name="View" type="Node3D"]\n\n'
            '[node name="Camera" type="Camera3D" parent="."]\ncurrent = true\nfar = 60.0\n\n'
            + _box_node("Crate", 0, 0, -6, extra='script = ExtResource("1_crate")\n')
            + _box_node("Subject", 0.15, 0, -0.3, mesh="rod")
            + _box_node("Past", -2, 0, -6)
            + _box_node("Gone", 0, 0, 5))


def _framing(obj):
    """Expected framing from the older fields: near cut, then bounds, then occlusion."""
    if obj["near_clipped"]:
        return "near_cut"
    if obj["camera_inside_bounds"]:
        return "inside_bounds"
    return obj["occlusion"] if obj["occlusion"] in ("blocked", "partial", "unknown") else "visible"


def _risk(obj):
    return tuple(obj.get(k) for k in RISK_KEYS)


PERSP_CAMERA = ""  # Defaults: perspective, fov 75 (vertical), near 0.05, far 4000.
ORTHO_CAMERA = "projection = 1\nsize = 10.0\n"

NODES = ["Target", "Behind", "Offscreen", "Edge", "Group/Inside", "Masked", "Marker", "Empty", "Missing",
         "Shielded", "Halved", "Slide"]
POINTS = [[320, 180], [5, 5], [700, 10], [-1, 0]]
EXPECTED = {"Target": "in_view", "Behind": "behind", "Offscreen": "outside", "Edge": "in_view",
            "Group/Inside": "hidden", "Masked": "layer_masked", "Marker": "not_mesh", "Empty": "empty",
            "Missing": "missing", "Shielded": "in_view", "Halved": "in_view", "Slide": "in_view"}
PX = 1.5


def _near(a, b, eps=PX):
    return isinstance(a, (int, float)) and abs(a - b) <= eps


def _bounds(obj, want):
    got = obj.get("bounds")
    return (isinstance(got, list) and len(got) == 4 and all(_near(g, w) for g, w in zip(got, want)))


def _row_shape(row, frame, t):
    addons_require(isinstance(row, dict) and row.get("frame") == frame and _near(row.get("t"), t, 1e-6),
                   "view_3d row frame or time differs")


def _check_object_fields(obj, clearance=False):
    """Bounds and occlusion only for in_view; fixed field types. Framing only with clearance."""
    status = obj.get("status")
    if status == "in_view":
        b = obj.get("bounds")
        addons_require(isinstance(b, list) and len(b) == 4 and b[0] >= 0 and b[1] >= 0
                       and b[0] + b[2] <= W + 1e-6 and b[1] + b[3] <= H + 1e-6 and b[2] >= 0 and b[3] >= 0,
                       "view_3d bounds malformed for " + obj.get("node", "?"))
        addons_require(type(obj.get("clipped")) is bool and obj.get("occlusion") in {"clear", "partial", "blocked", "unknown"}
                       and obj.get("samples") == 9 and type(obj.get("blocked")) is int and 0 <= obj["blocked"] <= 9
                       and isinstance(obj.get("blockers"), list), "view_3d occlusion fields malformed " + repr(obj))
        near, inside, risk = _risk(obj)
        addons_require(all(type(v) is bool for v in (near, inside, risk))
                       and risk == (near or (inside and b[2] >= W * 0.9 and b[3] >= H * 0.9)),
                       "view_3d camera clip fields malformed for " + obj.get("node", "?"))
        if obj["occlusion"] == "clear":
            addons_require(obj["blocked"] == 0 and obj["blockers"] == [], "clear object reports blockers")
        if obj["occlusion"] == "blocked":
            addons_require(obj["blocked"] == 9 and obj["blockers"], "blocked object lacks blockers")
        if obj["occlusion"] == "partial":
            addons_require(0 < obj["blocked"] < 9 and obj["blockers"], "partial occlusion counts differ")
        if clearance:
            fraction = obj.get("bounds_fraction")
            addons_require(type(fraction) in (int, float) and 0 <= fraction <= 1
                           and abs(fraction - b[2] * b[3] / (W * H)) <= 5e-4,
                           "view_3d bounds_fraction differs from the clipped bounds for " + obj.get("node", "?"))
            addons_require(obj.get("framing") == _framing(obj),
                           "view_3d framing differs for " + obj.get("node", "?") + ", got " + repr(obj.get("framing"))[:40])
        else:
            addons_require(not (set(FRAMING_KEYS) & obj.keys()), "view_3d reports framing without clearance")
    else:
        addons_require(not ({"bounds", "clipped", "occlusion", "samples", "blocked", "blockers", *RISK_KEYS, *FRAMING_KEYS}
                            & obj.keys()), "view_3d reports bounds, occlusion or framing for " + str(status))


def check_view_3d(cfg: rah_build.Config, tmp: Path) -> None:
    from .protocol import protocol_error_code, protocol_snapshot

    project = fresh_fixture(tmp, "view3d-project")
    for old in project.glob("main.*"):
        old.unlink()
    files = {"project.godot": PROJECT, "door.gd": DOOR,
             "persp.tscn": _scene(PERSP_CAMERA, True), "ortho.tscn": _scene(ORTHO_CAMERA, False),
             "nocam.tscn": _scene(None, False)}
    # An unrequested mesh must never be silently dropped from the blocker scan.
    files["limit.tscn"] = _scene("", False) + "".join(_box_node(f"Box{i}", 0, 0, -5) for i in range(513))
    files["dynamic.tscn"] = _scene("", False).replace("load_steps=5", "load_steps=6").replace(
        '[node name="View"', '[sub_resource type="ImmediateMesh" id="dynamic"]\n\n[node name="View"'
    ) + _box_node("Dynamic", 0, 0, -5, mesh="dynamic")
    files["inside.tscn"] = _scene("", False) + _box_node("Shell", 0, 0, 0)
    files.update({"shell.gd": SHELL, "risk_persp.tscn": _risk_scene(PERSP_CAMERA),
                  "risk_ortho.tscn": _risk_scene(ORTHO_CAMERA)})
    # Cutters: Rod and Pen/Scrape, plus the extra rods: 2 (listed), 16 (exactly the cap), 19 (over it).
    files.update({"cut_few.tscn": _clearance_scene(0), "cut_cap.tscn": _clearance_scene(14),
                  "cut_many.tscn": _clearance_scene(17)})
    files.update({"crate.gd": CRATE, "enter.tscn": _enter_scene()})
    for name, text in files.items():
        (project / name).write_text(text, encoding="utf-8", newline="\n")
    client = start_client(cfg, project, tmp / "view3d-data", "view3d")

    def run(scene, view, **extra):
        data = addons_call(client, "game_run", dict(scene=scene, duration=1, view_3d=view, **extra))
        addons_require(data.get("exit_code") == 0 and not data.get("errors") and not data.get("warnings"), "view_3d run failed")
        rows = data.get("views_3d")
        addons_require(isinstance(rows, list), "game_run lacks views_3d")
        for row in rows:
            # Clearance is opt-in and only on successful rows.
            addons_require(isinstance(row, dict) and ("clearance" in row)
                           == (view.get("clearance") is True and row.get("status") == "ok"),
                           "view_3d clearance presence differs from the request")
        return rows

    def objects(row):
        found = {o.get("node"): o for o in row.get("objects", [])}
        addons_require(list(found) == list(row_nodes) and len(found) == len(row.get("objects", [])),
                       "view_3d objects differ from request order")
        for o in found.values():
            _check_object_fields(o, "clearance" in row)
        addons_require(row.get("camera_clip_risks") == [n for n, o in found.items() if o.get("camera_clip_risk")],
                       "view_3d camera_clip_risks differs from flagged objects")
        return found

    try:
        initialize(client)
        root = Path(addons_call(client, "host_info")["project"]["path"])
        tools = client.request("tools/list")["result"]["tools"]
        schema = next(t["inputSchema"] for t in tools if t["name"] == "game_run")["properties"]["view_3d"]
        addons_require(schema.get("required") == ["at"]
                       and set(schema["properties"]) == {"at", "nodes", "points", "clearance"}
                       and schema.get("additionalProperties") is False, "view_3d schema differs")
        flag = schema["properties"]["clearance"]
        addons_require(isinstance(flag, dict) and flag.get("type") == "boolean" and flag.get("default", False) is False,
                       "view_3d clearance schema is not an optional boolean defaulting to false")

        # Perspective: f = 180 / tan(37.5 deg) = 234.57 px per unit at depth 1.
        f = (H / 2) / math.tan(math.radians(37.5))
        row_nodes = NODES
        rows = run("res://persp.tscn", {"at": [0, 0.5, 1], "nodes": NODES, "points": POINTS})
        addons_require(len(rows) == 3, "perspective view_3d row count differs")
        for row, frame, t in zip(rows, (0, 30, 60), (0, 0.5, 1)):
            _row_shape(row, frame, t)
            addons_require(row.get("status") == "ok" and row.get("camera") == "Camera" and row.get("size") == [W, H],
                           "perspective view_3d header differs")
            objs = objects(row)
            for node, want in EXPECTED.items():
                addons_require(objs[node]["status"] == want, "perspective status differs for " + node)
            half = 0.5 / 5.5 * f  # front face of the unit box at z=-6
            addons_require(_bounds(objs["Target"], [W / 2 - half, H / 2 - half, 2 * half, 2 * half])
                           and objs["Target"]["clipped"] is False and objs["Target"]["occlusion"] == "clear",
                           "perspective Target bounds or occlusion differ")
            addons_require(objs["Edge"]["clipped"] is True and _near(objs["Edge"]["bounds"][0] + objs["Edge"]["bounds"][2], W),
                           "edge mesh not reported clipped at the right border")
            addons_require(objs["Shielded"]["occlusion"] == "blocked" and objs["Shielded"]["blockers"] == ["Wall"],
                           "static blocker not reported")
            addons_require(objs["Halved"]["occlusion"] == "partial" and objs["Halved"]["blockers"] == ["HalfWall"],
                           "partial blocker not reported")
            slide = objs["Slide"]
            if frame == 0:
                addons_require(slide["occlusion"] == "blocked" and slide["blockers"] == ["Door"],
                               "moving blocker not reported before it moves")
            else:
                addons_require(slide["occlusion"] == "clear", "moving blocker still reported after it moved")
            picks = row.get("picks")
            addons_require(isinstance(picks, list) and [p.get("point") for p in picks] == POINTS,
                           "view_3d picks differ from request order")
            hit, miss, out_a, out_b = picks
            pos = hit.get("position")
            addons_require(hit.get("status") == "hit" and hit.get("node") == "Target"
                           and isinstance(pos, list) and len(pos) == 3
                           and all(_near(a, b, 1e-2) for a, b in zip(pos, [0, 0, -5.5])), "center pick differs")
            addons_require(miss.get("status") == "miss" and "node" not in miss and "position" not in miss,
                           "corner pick differs")
            addons_require(out_a.get("status") == "outside" and out_b.get("status") == "outside"
                           and not ({"node", "position"} & (out_a.keys() | out_b.keys())), "offscreen pick differs")

        # Orthogonal: size 10 spans 360 px vertically, 36 px per unit regardless of depth.
        row_nodes = ["Target", "Behind", "Edge", "Missing"]
        rows = run("res://ortho.tscn", {"at": [0, 1], "nodes": row_nodes, "points": [[320, 180]]})
        addons_require(len(rows) == 2, "orthogonal view_3d row count differs")
        for row, frame in zip(rows, (0, 60)):
            _row_shape(row, frame, frame / 60)
            addons_require(row.get("status") == "ok" and row.get("camera") == "Camera", "orthogonal header differs")
            objs = objects(row)
            addons_require(_bounds(objs["Target"], [302, 162, 36, 36]) and objs["Target"]["clipped"] is False,
                           "orthogonal Target bounds differ")
            addons_require(objs["Behind"]["status"] == "behind" and objs["Missing"]["status"] == "missing",
                           "orthogonal statuses differ")
            # Edge spans x 6.3..7.3 -> 546.8..582.8 px, inside the 640 px width with an ortho camera.
            addons_require(_bounds(objs["Edge"], [546.8, 162, 36, 36]) and objs["Edge"]["clipped"] is False,
                           "orthogonal edge bounds differ")
            addons_require(row["picks"][0].get("status") == "hit" and row["picks"][0].get("node") == "Target",
                           "orthogonal pick differs")

        row_nodes = ["Target"]
        rows = run("res://nocam.tscn", {"at": [0, 1], "nodes": ["Target"], "points": [[320, 180]]})
        addons_require(len(rows) == 2 and all(r.get("status") == "no_camera" and "camera" not in r for r in rows),
                       "missing camera not reported")

        # Points alone are enough.
        row_nodes = []
        rows = run("res://persp.tscn", {"at": [0.5], "points": [[320, 180]]})
        addons_require(len(rows) == 1 and rows[0]["frame"] == 30 and rows[0]["picks"][0]["status"] == "hit", "points-only view_3d differs")

        rows = run("res://inside.tscn", {"at": [0.25], "nodes": ["Shell"], "points": [[320, 180]]})
        shell = rows[0]["objects"][0]
        addons_require(shell["clipped"] and _bounds(shell, [0, 0, W, H]) and rows[0]["picks"][0]["node"] == "Shell",
                       "camera inside mesh failed frustum clipping or near-plane pick")
        addons_require(_risk(shell) == (False, True, True) and rows[0].get("camera_clip_risks") == ["Shell"],
                       "camera inside mesh not reported as a clip risk")

        # Camera clip risk. Perspective: the Shell sides leave the side planes before the near
        # plane, so only bounds plus frame fill flag it. Orthographic: the near plane cuts them in view.
        row_nodes = RISK_NODES
        for scene, shell_near in (("risk_persp", False), ("risk_ortho", True)):
            rows = run(f"res://{scene}.tscn", {"at": [0, 0.5], "nodes": RISK_NODES})
            addons_require(len(rows) == 2 and all(r.get("status") == "ok" for r in rows), scene + " rows differ")
            for row, enclosed in zip(rows, (True, False)):
                objs = objects(row)
                addons_require(all(o["status"] == "in_view" for o in objs.values()), scene + " statuses differ")
                addons_require(_risk(objs["Shell"]) == ((shell_near, True, True) if enclosed else (False, False, False)),
                               scene + " enclosing mesh risk differs, enclosed=" + str(enclosed))
                addons_require(_risk(objs["Rod"]) == (True, False, True), scene + " near-only intersection differs")
                addons_require(_bounds(objs["Wall"], [0, 0, W, H]) and _risk(objs["Wall"]) == (False, False, False),
                               scene + " frame-filling wall flagged")
                addons_require(_risk(objs["Side"]) == (False, False, False), scene + " ordinary mesh flagged")
                addons_require(row["camera_clip_risks"] == (["Shell", "Rod"] if enclosed else ["Rod"]),
                               scene + " camera_clip_risks differs")
        for scene, reason in (("limit", "limit"), ("dynamic", "unsupported_geometry")):
            rows = run(f"res://{scene}.tscn", {"at": [0.25], "nodes": ["Target"]})
            addons_require(len(rows) == 1 and rows[0]["status"] == reason and "objects" not in rows[0],
                           "incomplete geometry scan reported a result")

        # Clearance. Explicit false is the same as omitting it.
        row_nodes = ["Target"]
        rows = run("res://persp.tscn", {"at": [0.5], "nodes": ["Target"], "clearance": False})
        addons_require(len(rows) == 1 and objects(rows[0])["Target"]["status"] == "in_view", "clearance opt-out differs")
        # Nothing near the camera: clear, and enough on its own without nodes or points.
        rows = run("res://persp.tscn", {"at": [0, 0.5, 1], "clearance": True})
        addons_require(len(rows) == 3 and all(r.get("status") == "ok" for r in rows), "clearance-only rows differ")
        for row, frame in zip(rows, (0, 30, 60)):
            _row_shape(row, frame, frame / 60)
            _check_clearance(row, [], "open scene")
        # A camera merely inside a mesh's bounds is a box-only risk, not a cut.
        row_nodes = ["Shell"]
        rows = run("res://inside.tscn", {"at": [0.25], "nodes": ["Shell"], "clearance": True})
        addons_require(_risk(objects(rows[0])["Shell"]) == (False, True, True) and rows[0]["camera_clip_risks"] == ["Shell"],
                       "clearance changed the per-object clip risk")
        _check_clearance(rows[0], [], "box-only risk")
        shell = rows[0]["objects"][0]
        addons_require(shell["framing"] == "inside_bounds" and _near(shell["bounds_fraction"], 1, 1e-3),
                       "camera inside a frame-filling box not framed as inside_bounds")
        # Cuts are found without being requested, alongside unchanged requested objects.
        row_nodes = ["Side"]
        for scene, enclosed_cut in (("risk_persp", ["Rod"]), ("risk_ortho", ["Shell", "Rod"])):
            for view in ({"at": [0, 0.5], "clearance": True}, {"at": [0, 0.5], "nodes": ["Side"], "clearance": True}):
                rows = run(f"res://{scene}.tscn", view)
                addons_require(len(rows) == 2 and all(r.get("status") == "ok" for r in rows), scene + " clearance rows differ")
                _check_clearance(rows[0], enclosed_cut, scene + " enclosed")
                _check_clearance(rows[1], ["Rod"], scene + " released")
                if "nodes" in view:
                    for row in rows:
                        addons_require(_risk(objects(row)["Side"]) == (False, False, False) and row["camera_clip_risks"] == [],
                                       scene + " requested object changed by clearance")
        # Framing follows occlusion for ordinary meshes, and other statuses carry neither field.
        row_nodes = NODES
        rows = run("res://persp.tscn", {"at": [0, 0.5, 1], "nodes": NODES, "clearance": True})
        addons_require(len(rows) == 3 and all(r.get("status") == "ok" for r in rows), "framing rows differ")
        half = 0.5 / 5.5 * f
        for row, frame in zip(rows, (0, 30, 60)):
            objs = objects(row)
            _check_clearance(row, [], "framing in the open scene")
            for node, want in EXPECTED.items():
                addons_require(objs[node]["status"] == want, "clearance changed the status of " + node)
            addons_require(objs["Target"]["framing"] == "visible" and _bounds(objs["Target"], [W / 2 - half, H / 2 - half, 2 * half, 2 * half])
                           and _near(objs["Target"]["bounds_fraction"], (2 * half) ** 2 / (W * H), 5e-4),
                           "unobstructed Target framing or bounds_fraction differs")
            addons_require(objs["Edge"]["framing"] == "visible" and objs["Edge"]["clipped"] is True,
                           "side-clipped mesh not framed as visible")
            addons_require(objs["Shielded"]["framing"] == "blocked" and objs["Halved"]["framing"] == "partial",
                           "static blocker framing differs")
            addons_require(objs["Slide"]["framing"] == ("blocked" if frame == 0 else "visible"),
                           "moving blocker framing differs")
        # The near cut outranks every occlusion state, here on the Rod in both projections.
        row_nodes = RISK_NODES
        for scene in ("risk_persp", "risk_ortho"):
            rows = run(f"res://{scene}.tscn", {"at": [0, 0.5], "nodes": RISK_NODES, "clearance": True})
            addons_require(len(rows) == 2, scene + " framing rows differ")
            for row, enclosed in zip(rows, (True, False)):
                objs = objects(row)
                addons_require(_risk(objs["Rod"]) == (True, False, True) and objs["Rod"]["framing"] == "near_cut",
                               scene + " near-only intersection not framed as near_cut")
                addons_require(_bounds(objs["Wall"], [0, 0, W, H]) and _near(objs["Wall"]["bounds_fraction"], 1, 1e-3)
                               and objs["Wall"]["framing"] in ("visible", "blocked", "partial"),
                               scene + " frame-filling wall framed as a camera problem")
                if not enclosed:
                    # The rod covers the left column of Side's rays in perspective only.
                    side = objs["Side"]
                    perspective = scene == "risk_persp"
                    addons_require(objs["Shell"]["framing"] == ("blocked" if perspective else "partial")
                                   and side["framing"] == ("partial" if perspective else "visible")
                                   and side["blockers"] == (["Rod"] if perspective else []),
                                   scene + " released meshes framing differs " + repr((objs["Shell"], side)))
        # The camera enters the Crate. Its far faces still answer every ray, so occlusion stays
        # clear with nearly full bounds; only framing says the near plane cuts it. Then it recovers.
        row_nodes = ENTER_NODES
        cut_left = W / 2 - 0.06 / 0.05 * f  # Left face 0.06 off axis, cut by the near plane at 0.05.
        for view in ({"at": [0, 0.5, 1], "nodes": ENTER_NODES, "clearance": True}, {"at": [0, 0.5, 1], "nodes": ENTER_NODES}):
            rows = run("res://enter.tscn", view)
            addons_require(len(rows) == 3 and all(r.get("status") == "ok" for r in rows), "entering camera rows differ")
            on, seen = "clearance" in view, [objects(row) for row in rows]
            for row, frame, objs in zip(rows, (0, 30, 60), seen):
                _row_shape(row, frame, frame / 60)
                entered = frame == 30
                crate, subject, past = objs["Crate"], objs["Subject"], objs["Past"]
                addons_require(objs["Gone"]["status"] == "behind" and all(o["status"] == "in_view" for o in (crate, subject, past)),
                               "entering camera statuses differ")
                # The misleading part: clear, nine target hits and no blockers while the camera is inside.
                addons_require(crate["occlusion"] == "clear" and crate["blocked"] == 0 and crate["blockers"] == [],
                               "Crate occlusion differs, entered=" + str(entered))
                addons_require(_risk(crate) == ((True, True, True) if entered else (False, False, False))
                               and row["camera_clip_risks"] == (["Crate"] if entered else []),
                               "Crate clip risk differs, entered=" + str(entered))
                addons_require(_bounds(crate, [cut_left, 0, W - cut_left, H] if entered
                                       else [W / 2 - half, H / 2 - half, 2 * half, 2 * half])
                               and crate["clipped"] is entered, "Crate bounds differ, entered=" + str(entered))
                addons_require(subject["occlusion"] == "clear" and _risk(subject) == (False, False, False)
                               and _bounds(subject, seen[0]["Subject"]["bounds"]), "Subject changed while the camera entered the Crate")
                addons_require((past["occlusion"], past["blockers"]) == (("blocked", ["Crate"]) if entered else ("clear", []))
                               and _risk(past) == (False, False, False), "Past occlusion differs, entered=" + str(entered))
                if not on:
                    continue
                _check_clearance(row, ["Crate"] if entered else [], "entering camera")
                if entered:
                    addons_require(crate["framing"] == "near_cut" and 0.9 < crate["bounds_fraction"] < 1
                                   and _near(crate["bounds_fraction"], (W - cut_left) / W, 3e-3),
                                   "camera inside the Crate not framed as near_cut with nearly full bounds")
                else:
                    addons_require(crate["framing"] == "visible"
                                   and _near(crate["bounds_fraction"], (2 * half) ** 2 / (W * H), 5e-4),
                                   "Crate framing did not start or recover as visible")
                addons_require(subject["framing"] == "visible"
                               and _near(subject["bounds_fraction"], seen[0]["Subject"]["bounds_fraction"], 1e-6),
                               "Subject framing changed while the camera entered the Crate")
                addons_require(past["framing"] == ("blocked" if entered else "visible"), "Past framing differs")
        # Unrequested wall under a parent, hidden and layer-masked controls, then the path cap.
        rows = run("res://cut_few.tscn", {"at": [0, 0.5], "clearance": True})
        addons_require(len(rows) == 2, "cut_few rows differ")
        for row in rows:
            _check_clearance(row, ["Rod", "Pen/Scrape"], "unrequested wall")
        many = ["Rod", "Pen/Scrape"] + [f"Rod{i}" for i in range(17)]
        rows = run("res://cut_cap.tscn", {"at": [0.5], "clearance": True})
        _check_clearance(rows[0], many[:16], "sixteen cutters")
        rows = run("res://cut_many.tscn", {"at": [0.5], "points": [[5, 5]], "clearance": True})
        _check_clearance(rows[0], many, "over the cap")
        addons_require(rows[0]["clearance"]["truncated"] is True and len(rows[0]["clearance"]["nodes"]) == 16
                       and rows[0]["clearance"]["count"] == 19, "clearance cap differs")
        # Unsuccessful rows carry no clearance (run() checks its absence).
        rows = run("res://nocam.tscn", {"at": [0, 1], "clearance": True})
        addons_require(len(rows) == 2 and all(r.get("status") == "no_camera" for r in rows), "clearance without a camera differs")
        rows = run("res://limit.tscn", {"at": [0.25], "clearance": True})
        addons_require(len(rows) == 1 and rows[0]["status"] == "limit", "clearance over the scan limit differs")

        before = protocol_snapshot(root)
        bad = [
            {"at": []}, {"at": [0, 1]}, {"at": [0, 1], "clearance": False},
            {"at": [0, 1], "clearance": "true"}, {"at": [0, 1], "clearance": 1},
            {"at": [0, 1], "clearance": None}, {"at": [0, 1], "clearance": [True]},
            {"at": [0, 1], "nodes": ["Target"], "clearance": "false"}, {"at": [0, 1], "nodes": ["Target"], "clearance": 0},
            {"at": [0, 1], "nodes": ["Target"], "clearance": None},
            {"at": [0, 0.1, 0.2, 0.3, 0.4, 0.5, 0.6, 0.7, 1], "nodes": ["Target"]},
            {"at": [0, 0.001, 1], "nodes": ["Target"]},
            {"at": [0, 2], "nodes": ["Target"]}, {"at": [-1, 1], "nodes": ["Target"]},
            {"at": [0.5], "nodes": ["%Target"]},
            {"at": [0, 1], "nodes": [f"N{i}" for i in range(17)]},
            {"at": [0, 1], "points": [[1, 1]] * 17},
            {"at": [0, 1], "nodes": ["/View/Target"]}, {"at": [0, 1], "nodes": ["Group/../Target"]},
            {"at": [0, 1], "nodes": ["Target:mesh"]}, {"at": [0, 1], "nodes": ["Target", "Target"]},
            {"at": [0, 1], "nodes": [""]},
            {"at": [0, 1], "points": [[1]]}, {"at": [0, 1], "points": [[1, 2, 3]]},
        ]
        for view in bad:
            reply = client.request("tools/call", {"name": "game_run",
                                                  "arguments": {"scene": "res://persp.tscn", "duration": 1, "view_3d": view}})
            code = reply.get("error", {}).get("code") or protocol_error_code(reply.get("result", {}))
            addons_require(code in (-32602, "bad_argument"), "view_3d argument not refused")
        for extra in ({"interactive": "start"}, {"instances": ["a", "b"]}):
            for view in ({"at": [0, 1], "nodes": ["Target"]}, {"at": [0, 1], "clearance": True}):
                reply = client.request("tools/call", {"name": "game_run", "arguments": dict(
                    scene="res://persp.tscn", duration=1, view_3d=view, **extra)})
                addons_require(protocol_error_code(reply.get("result", {})) == "bad_argument",
                               "view_3d accepted outside a single noninteractive run")
        reply = client.request("tools/call", {"name": "game_run", "arguments": {
            "scene": "res://persp.tscn", "duration": 1, "view_3d": {"at": [0, 1], "nodes": ["Target"], "extra": 1}}})
        addons_require(reply.get("error", {}).get("code") == -32602, "unknown view_3d key not refused")
        addons_require(protocol_snapshot(root) == before, "view_3d refusals changed the project")
    finally:
        client.close()
