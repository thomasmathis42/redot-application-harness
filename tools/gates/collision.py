"""M10.3b. mesh_create_collision regression coverage for the MCP gate.

Covers every kind on a mesh root and a translated local child, saved and unsaved edits,
persistence through close/reopen, classes and ownership after reload, one-step undo/redo,
exact transaction_revert, and refusals that leave files and history untouched. Physics
behaviour and official export checks live elsewhere.
"""
from __future__ import annotations

from pathlib import Path

import rah_build

from .addons import addons_call, addons_require
from .common import fresh_fixture, initialize, start_client

KINDS = ("trimesh", "convex", "multiple_convex")
SHAPE_CLASS = {"trimesh": "ConcavePolygonShape3D", "convex": "ConvexPolygonShape3D",
               "multiple_convex": "ConvexPolygonShape3D"}

PART = """[gd_scene load_steps=2 format=3]

[sub_resource type="BoxMesh" id="BoxMesh_part"]

[node name="Part" type="Node3D"]

[node name="Inner" type="MeshInstance3D" parent="."]
mesh = SubResource("BoxMesh_part")
"""

MESHES = """[gd_scene load_steps=5 format=3]

[ext_resource type="PackedScene" path="res://part.tscn" id="1_part"]

[sub_resource type="BoxMesh" id="BoxMesh_main"]

[sub_resource type="PlaneMesh" id="PlaneMesh_flat"]

[sub_resource type="TorusMesh" id="TorusMesh_ring"]
rings = 16
ring_segments = 8

[node name="Crate" type="MeshInstance3D"]
mesh = SubResource("BoxMesh_main")

[node name="Prop" type="MeshInstance3D" parent="."]
transform = Transform3D(0, 0, 2, 0, 2, 0, -2, 0, 0, 2, 0.5, -3)
mesh = SubResource("BoxMesh_main")

[node name="Ring" type="MeshInstance3D" parent="."]
mesh = SubResource("TorusMesh_ring")

[node name="Flat" type="MeshInstance3D" parent="."]
mesh = SubResource("PlaneMesh_flat")

[node name="Other" type="Node3D" parent="."]

[node name="Empty" type="MeshInstance3D" parent="."]

[node name="Taken" type="MeshInstance3D" parent="."]
mesh = SubResource("BoxMesh_main")

[node name="Taken_col" type="Node3D" parent="Taken"]

[node name="Part" parent="." instance=ExtResource("1_part")]
"""

INHERITED = """[gd_scene load_steps=2 format=3]

[ext_resource type="PackedScene" path="res://part.tscn" id="1_part"]

[node name="Part" instance=ExtResource("1_part")]
"""


def check_mesh_collision(cfg: rah_build.Config, tmp: Path) -> None:
    from .protocol import protocol_snapshot

    project = fresh_fixture(tmp, "collision-project")
    for name, text in (("part.tscn", PART), ("meshes.tscn", MESHES), ("inherited.tscn", INHERITED)):
        (project / name).write_text(text, encoding="utf-8", newline="\n")
    client = start_client(cfg, project, tmp / "collision-data", "collision")
    scene = "res://meshes.tscn"

    def call(tool, **args):
        return addons_call(client, tool, args)

    def nodes(path=scene):
        return {n["path"]: n for n in call("scene_read", path=path)["nodes"]}

    def history(path=scene):
        return call("editor_history", scene=path)

    def transactions():
        return [t["id"] for t in call("transaction_list")["transactions"]]

    def text():
        return (root / "meshes.tscn").read_bytes()

    def prop(node, name):
        return call("node_get_property", scene=scene, node=node, property=name).get("value")

    def refuse(args, error, reason=None, path=scene, protocol=False):
        before, steps, ids = protocol_snapshot(root), history(path), transactions()
        if protocol:
            reply = client.request("tools/call", {"name": "mesh_create_collision", "arguments": args})
            addons_require(reply.get("error", {}).get("code") == -32602,
                           "mesh_create_collision schema did not reject " + error)
        else:
            addons_call(client, "mesh_create_collision", args, error=error, mentions=reason)
        addons_require(protocol_snapshot(root) == before and history(path) == steps and transactions() == ids,
                       "mesh_create_collision refusal changed files or history: " + error)

    def check_result(data, node, kind, saved):
        mesh = "" if node == "." else node + "/"
        name = ("Crate" if node == "." else node) + "_col"
        body = mesh + name
        addons_require(data.get("scene") == scene and data.get("node") == node and data.get("kind") == kind
                       and data.get("body") == body and data.get("history") == "scene",
                       "mesh_create_collision result differs for " + kind)
        shapes = data.get("shapes")
        addons_require(isinstance(shapes, list) and shapes and data.get("shape_count") == len(shapes)
                       and all(isinstance(s, str) and s.startswith(body + "/") and s.count("/") == body.count("/") + 1
                               for s in shapes) and (kind == "multiple_convex" or len(shapes) == 1),
                       "mesh_create_collision shapes differ for " + kind)
        addons_require(isinstance(data.get("transaction"), dict) == saved,
                       "mesh_create_collision save metadata differs for " + kind)
        return body, shapes

    def check_saved(body, shapes, kind):
        found = nodes()
        addons_require(found.get(body, {}).get("type") == "StaticBody3D"
                       and all(found.get(s, {}).get("type") == "CollisionShape3D" for s in shapes)
                       and not any(p.startswith(body + "/") and p not in shapes for p in found),
                       "saved collision nodes differ for " + kind)
        saved_text = text().decode("utf-8")
        addons_require(f'type="{SHAPE_CLASS[kind]}"' in saved_text, "saved shape class differs for " + kind)

    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        call("scene_open", path=scene)
        base = nodes()

        # Every kind on the mesh root (saved) and on a translated local child (unsaved, then saved).
        for kind in KINDS:
            pristine, steps = text(), len(history()["actions"])
            data = call("mesh_create_collision", scene=scene, node=".", kind=kind)
            body, shapes = check_result(data, ".", kind, True)
            addons_require(len(history()["actions"]) == steps + 1, "create collision is not one undo step")
            check_saved(body, shapes, kind)
            call("editor_undo", scene=scene, save=False)
            addons_require(history()["position"] == steps - 1, "root collision undo failed")
            call("editor_redo", scene=scene, save=False)
            addons_require(not history()["unsaved"], "root collision redo missed saved state")
            call("scene_close", path=scene)
            call("scene_open", path=scene)
            check_saved(body, shapes, kind)
            refuse(dict(scene=scene, node=".", kind=kind), "conflict", "exists")
            # Reopened scenes start a fresh history; reproduce the undo test on a live edit.
            call("transaction_revert", id=data["transaction"]["id"])
            addons_require(text() == pristine and nodes() == base, "root collision revert not exact for " + kind)

            call("scene_open", path=scene)
            steps = len(history()["actions"])
            data = call("mesh_create_collision", scene=scene, node="Prop", kind=kind, save=False)
            body, shapes = check_result(data, "Prop", kind, False)
            addons_require(text() == pristine and history()["unsaved"] is True
                           and len(history()["actions"]) == steps + 1, "unsaved collision reached disk")
            transform = prop("Prop", "global_transform")
            addons_require(transform and prop(body, "global_transform") == transform,
                           "collision body is not aligned with the transformed mesh")
            call("editor_undo", scene=scene, save=True)
            addons_require(nodes() == base, "collision undo left nodes for " + kind)
            call("editor_redo", scene=scene, save=True)
            check_saved(body, shapes, kind)
            call("editor_undo", scene=scene, save=True)
            addons_require(nodes() == base, "collision redo/undo differs for " + kind)

            prior = text()
            saved = call("mesh_create_collision", scene=scene, node="Prop", kind=kind, save=True)
            check_result(saved, "Prop", kind, True)
            call("scene_close", path=scene)
            call("scene_open", path=scene)
            check_saved(body, shapes, kind)
            call("transaction_revert", id=saved["transaction"]["id"])
            addons_require(text() == prior and nodes() == base, "child collision revert differs for " + kind)
            call("scene_save", path=scene)

        # A box needs only one hull. Check that a real decomposition keeps every shape on reload.
        ring = call("mesh_create_collision", scene=scene, node="Ring", kind="multiple_convex")
        body, shapes = check_result(ring, "Ring", "multiple_convex", True)
        addons_require(2 <= len(set(shapes)) == len(shapes) <= 32, "ring did not produce distinct hulls")
        call("scene_close", path=scene)
        call("scene_open", path=scene)
        check_saved(body, shapes, "multiple_convex")
        call("transaction_revert", id=ring["transaction"]["id"])

        # Refusals: no file, history or transaction change.
        call("scene_open", path=scene)
        call("scene_save", path=scene)
        good = dict(scene=scene, node="Prop", kind="trimesh")
        refuse(dict(good, kind="sphere"), "bad kind", protocol=True)
        refuse({k: v for k, v in good.items() if k != "kind"}, "missing kind", protocol=True)
        refuse({k: v for k, v in good.items() if k != "node"}, "missing node", protocol=True)
        refuse({k: v for k, v in good.items() if k != "scene"}, "missing scene", protocol=True)
        refuse(dict(good, extra=True), "unknown argument", protocol=True)
        refuse(dict(good, node="Other"), "bad_argument", "not_mesh")
        refuse(dict(good, node="Empty"), "bad_argument", "no_mesh")
        for kind in ("convex", "multiple_convex"):
            refuse(dict(good, node="Flat", kind=kind), "bad_argument", "degenerate")
        refuse(dict(good, node="Missing"), "not_found")
        refuse(dict(good, node="../Crate"), "bad_argument")
        refuse(dict(good, node="Taken"), "conflict", "exists")
        refuse(dict(good, node="Part/Inner"), "not_editable", "original scene")
        call("scene_open", path="res://inherited.tscn")
        refuse(dict(good, scene="res://inherited.tscn", node="Inner"), "not_editable", "original scene",
               path="res://inherited.tscn")
        addons_require((root / "part.tscn").read_text(encoding="utf-8") == PART
                       and (root / "inherited.tscn").read_text(encoding="utf-8") == INHERITED,
                       "refusal changed fixture scenes")
    finally:
        addons_require(client.close() == 0, "collision client did not shut down")
