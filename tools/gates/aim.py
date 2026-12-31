"""M10.3c. node_look_at_3d regression coverage for the MCP gate.

Aims a root and children under a rotated, translated, uniformly scaled parent (plain Node3D,
Camera3D, light), with default and custom up vectors, and checks the world-space result from
scene_read/node_get_property: position and positive uniform scale preserved, local -Z toward the
target, Y on the up side. Also covers close/reload, save:false, one-step undo/redo,
transaction_revert, no-op calls and refusals that leave files and history untouched. Rendering
and engine-parity checks live in the GPU and parity gates.
"""
from __future__ import annotations

import math
from pathlib import Path

import rah_build

from .addons import addons_call, addons_require
from .common import fresh_fixture, initialize, start_client

PART = """[gd_scene format=3]

[node name="Part" type="Node3D"]

[node name="Inner" type="Node3D" parent="."]
"""

# Arm: rotated 90 degrees about Y, uniformly scaled by 2, translated. Cam keeps local scale 1.5.
RIG = """[gd_scene load_steps=2 format=3]

[ext_resource type="PackedScene" path="res://part.tscn" id="1_part"]

[node name="Rig" type="Node3D"]
transform = Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, 1, 2, 3)

[node name="Arm" type="Node3D" parent="."]
transform = Transform3D(0, 0, 2, 0, 2, 0, -2, 0, 0, 4, 0, -1)

[node name="Probe" type="Node3D" parent="Arm"]
transform = Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 1, 0)

[node name="Cam" type="Camera3D" parent="Arm"]
transform = Transform3D(1.5, 0, 0, 0, 1.5, 0, 0, 0, 1.5, 1, 0, 0)

[node name="Lamp" type="SpotLight3D" parent="Arm"]
transform = Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 2)

[node name="Plain" type="Node" parent="."]

[node name="Squash" type="Node3D" parent="."]
transform = Transform3D(1, 0, 0, 0, 2, 0, 0, 0, 1, 0, 0, 5)

[node name="Child" type="Node3D" parent="Squash"]

[node name="Mirror" type="Node3D" parent="."]
transform = Transform3D(-1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0)

[node name="Part" parent="." instance=ExtResource("1_part")]
"""

INHERITED = """[gd_scene load_steps=2 format=3]

[ext_resource type="PackedScene" path="res://part.tscn" id="1_part"]

[node name="Part" instance=ExtResource("1_part")]
"""

EPS = 1e-3


def _numbers(value) -> list[float]:
    import re
    addons_require(isinstance(value, dict) and value.get("type") == "Transform3D", "transform value differs")
    found = re.findall(r"[-+]?(?:[0-9]*\.)?[0-9]+(?:[eE][-+]?[0-9]+)?", value.get("text", "").partition("(")[2])
    addons_require(len(found) == 12, "transform text differs")
    return [float(n) for n in found]


def _columns(t):
    # Text form is basis rows (row-major), then origin.
    cols = [[t[r * 3 + c] for r in range(3)] for c in range(3)]
    return cols, t[9:12]


def _sub(a, b): return [x - y for x, y in zip(a, b)]
def _dot(a, b): return sum(x * y for x, y in zip(a, b))
def _len(a): return math.sqrt(_dot(a, a))
def _unit(a): return [x / _len(a) for x in a]


def _close(a, b, eps=EPS):
    return len(a) == len(b) and all(abs(x - y) <= eps * max(1, abs(x), abs(y)) for x, y in zip(a, b))


def check_aim_3d(cfg: rah_build.Config, tmp: Path) -> None:
    from .protocol import protocol_error_details, protocol_snapshot

    project = fresh_fixture(tmp, "aim-project")
    for name, text in (("part.tscn", PART), ("rig.tscn", RIG), ("inherited.tscn", INHERITED)):
        (project / name).write_text(text, encoding="utf-8", newline="\n")
    client = start_client(cfg, project, tmp / "aim-data", "aim")
    scene = "res://rig.tscn"

    def call(tool, **args):
        return addons_call(client, tool, args)

    def history(path=scene):
        return call("editor_history", scene=path)

    def transactions():
        return [t["id"] for t in call("transaction_list")["transactions"]]

    def text():
        return (root / "rig.tscn").read_bytes()

    def xform(node, name="global_transform"):
        return _numbers(call("node_get_property", scene=scene, node=node, property=name).get("value"))

    def refuse(args, error, reason=None, *, path=scene, protocol=False):
        before, steps, ids = protocol_snapshot(root), history(path), transactions()
        if protocol:
            reply = client.request("tools/call", {"name": "node_look_at_3d", "arguments": args})
            addons_require(reply.get("error", {}).get("code") == -32602,
                           "node_look_at_3d schema did not reject " + error)
        else:
            result = addons_call(client, "node_look_at_3d", args, error=error)
            if reason:
                addons_require(protocol_error_details(result).get("reason") == reason,
                               "node_look_at_3d refusal reason differs from " + reason)
        addons_require(protocol_snapshot(root) == before and history(path) == steps and transactions() == ids,
                       "node_look_at_3d refusal changed files or history: " + error)

    def check_aim(node, before_global, before_local, target, up=(0, 1, 0)):
        cols, origin = _columns(xform(node))
        old_cols, old_origin = _columns(before_global)
        addons_require(_close(origin, old_origin), "aim moved " + node)
        scale = _len(old_cols[0])
        addons_require(all(abs(_len(c) - scale) <= EPS * max(1, scale) for c in cols)
                       and all(abs(_dot(_unit(cols[i]), _unit(cols[j]))) <= EPS for i, j in ((0, 1), (0, 2), (1, 2))),
                       "aim basis is not orthogonal with the old uniform scale for " + node)
        x, y, z = cols
        det = _dot(x, [y[1] * z[2] - y[2] * z[1], y[2] * z[0] - y[0] * z[2], y[0] * z[1] - y[1] * z[0]])
        addons_require(det > 0, "aim flipped handedness for " + node)
        forward = [-v for v in _unit(z)]
        addons_require(_close(forward, _unit(_sub(list(target), origin))), "aim -Z does not face target for " + node)
        upu = _unit(list(up))
        addons_require(_dot(_unit(y), upu) > EPS and abs(_dot(_unit(x), upu)) <= EPS,
                       "aim up vector differs for " + node)
        local_cols, _ = _columns(xform(node, "transform"))
        old_local, _ = _columns(before_local)
        addons_require(all(abs(_len(c) - _len(old_local[0])) <= EPS * max(1, _len(old_local[0])) for c in local_cols),
                       "aim changed local scale for " + node)

    def aim(node, target, up=None, save=None, changed=True):
        args = dict(scene=scene, node=node, target=list(target))
        if up is not None:
            args["up"] = list(up)
        if save is not None:
            args["save"] = save
        data = call("node_look_at_3d", **args)
        addons_require(data.get("scene") == scene and data.get("node") == node and data.get("history") == "scene"
                       and data.get("changed") is changed, "node_look_at_3d result differs for " + node)
        addons_require(isinstance(data.get("transaction"), dict) == (changed and save is not False),
                       "node_look_at_3d save metadata differs for " + node)
        return data

    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        tools = client.request("tools/list")["result"]["tools"]
        schema = next(t["inputSchema"] for t in tools if t["name"] == "node_look_at_3d")
        props = schema["properties"]
        addons_require(set(schema["required"]) == {"scene", "node", "target"}
                       and props["up"]["default"] == [0, 1, 0] and props["save"]["default"] is True
                       and all(props[k]["items"]["type"] == "number" for k in ("up", "target")),
                       "node_look_at_3d schema differs")
        call("scene_open", path=scene)
        call("scene_save", path=scene)
        pristine = text()

        # Hand-computed: Probe sits at world (1,2,3)+(4,0,-1)+2*(0,1,0) = (5,4,2) under the rotated parent.
        addons_require(_close(_columns(xform("Arm/Probe"))[1], [5, 4, 2]), "aim fixture world placement differs")

        cases = (
            (".", (5, 2, -7), None),
            ("Arm/Probe", (5, 4, -8), None),            # world -Z: local axes differ under parent's rotation
            ("Arm/Cam", (0, 0, 0), None),
            ("Arm/Lamp", (9, -3, 4), (1, 0, 0)),
            ("Arm/Probe", (-2, 7, 2), (0, 0, 1)),
        )
        for node, target, up in cases:
            g, l = xform(node), xform(node, "transform")
            steps = len(history()["actions"])
            prior = text()
            data = aim(node, target, up)
            addons_require(len(history()["actions"]) == steps + 1 and not history()["unsaved"],
                           "aim is not one saved undo step for " + node)
            after_g, after_l = xform(node), xform(node, "transform")
            check_aim(node, g, l, target, up or (0, 1, 0))
            if node == "Arm/Probe" and up is None:
                cols, _ = _columns(after_g)
                addons_require(_close(_unit(cols[2]), [0, 0, 1]), "aim world -Z expected exactly toward -Z")
            call("scene_close", path=scene)
            call("scene_open", path=scene)
            addons_require(_close(xform(node), after_g) and _close(xform(node, "transform"), after_l),
                           "aim did not persist through reload for " + node)
            aim(node, target, up, changed=False)
            call("transaction_revert", id=data["transaction"]["id"])
            addons_require(text() == prior, "aim revert not exact for " + node)
            call("scene_open", path=scene)
        addons_require(text() == pristine, "aim cases left changes")

        # save:false stays in the editor; undo/redo are single steps; no-op adds nothing.
        g, l = xform("Arm/Cam"), xform("Arm/Cam", "transform")
        steps = len(history()["actions"])
        aim("Arm/Cam", (3, 1, 8), save=False)
        addons_require(text() == pristine and history()["unsaved"] is True
                       and len(history()["actions"]) == steps + 1, "unsaved aim reached disk")
        check_aim("Arm/Cam", g, l, (3, 1, 8))
        before_noop, noop_hist, ids = text(), history(), transactions()
        data = aim("Arm/Cam", (3, 1, 8), save=False, changed=False)
        addons_require(data.get("transaction") is None and text() == before_noop and history() == noop_hist
                       and transactions() == ids, "no-op aim changed state")
        aimed = xform("Arm/Cam")
        call("editor_undo", scene=scene, save=True)
        addons_require(_close(xform("Arm/Cam"), g) and text() == pristine, "aim undo differs")
        call("editor_redo", scene=scene, save=True)
        addons_require(_close(xform("Arm/Cam"), aimed), "aim redo differs")
        call("editor_undo", scene=scene, save=True)
        addons_require(text() == pristine, "aim undo after redo differs")

        # Refusals: no file, history or transaction change.
        call("scene_save", path=scene)
        good = dict(scene=scene, node="Arm/Probe", target=[0, 0, 0])
        for bad in ([0, 0], [0, 0, 0, 0], [1e25, 1, 0], [1e50, 1, 0]):
            refuse(dict(good, target=bad), "bad_argument", "bad_vector")
            refuse(dict(good, up=bad), "bad_argument", "bad_vector")
        for bad, label in ((["0", 0, 0], "string target"),
                           ([True, 0, 0], "boolean target"), ([None, 0, 0], "null target"), ({"x": 0}, "object target"),
                           ([[0], 0, 0], "nested target")):
            refuse(dict(good, target=bad), label, protocol=True)
            refuse(dict(good, up=bad), label.replace("target", "up"), protocol=True)
        refuse(dict(good, save="yes"), "string save", protocol=True)
        for key in ("scene", "node", "target"):
            refuse({k: v for k, v in good.items() if k != key}, "missing " + key, protocol=True)
        refuse(dict(good, extra=1), "unknown argument", protocol=True)
        probe = _columns(xform("Arm/Probe"))[1]
        for dy in (0, 4, -4):
            refuse(dict(good, target=[probe[0], probe[1] + dy, probe[2]]), "bad_argument", "degenerate")
        refuse(dict(good, up=[0, 0, 0]), "bad_argument", "degenerate")
        refuse(dict(good, node="Plain"), "bad_argument", "not_node_3d")
        for node in ("Squash", "Squash/Child", "Mirror"):
            refuse(dict(good, node=node), "bad_argument", "nonuniform")
        refuse(dict(good, node="Missing"), "not_found")
        refuse(dict(good, node="Part/Inner"), "not_editable")                   # foreign
        call("scene_open", path="res://inherited.tscn")
        refuse(dict(good, scene="res://inherited.tscn", node="Inner"), "not_editable", path="res://inherited.tscn")
        addons_require((root / "part.tscn").read_text(encoding="utf-8") == PART
                       and (root / "inherited.tscn").read_text(encoding="utf-8") == INHERITED
                       and text() == pristine, "aim refusal changed fixture scenes")
    finally:
        addons_require(client.close() == 0, "aim client did not shut down")
