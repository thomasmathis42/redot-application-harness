"""M10.3d navigation bake and route checks for the MCP gate.

Bakes a world-translated NavigationRegion3D from its child geometry, then queries paths in world
space: connected, disconnected and too-far endpoints, unsaved bakes, close/reload, save:false,
one-step undo/redo and exact transaction_revert. Shared sub-resources and external .tres meshes
stay untouched; refusals leave files, history and transactions unchanged.
"""
from __future__ import annotations

import math
from pathlib import Path

import rah_build

from .addons import addons_call, addons_require
from .common import fresh_fixture, initialize, start_client

# Deliberately finer than the map. Redot warns about this mismatch, which
# the path result must expose to a caller that cannot see the editor log.
TEMPLATE = """[gd_resource type="NavigationMesh" format=3]

[resource]
cell_size = 0.2
agent_radius = 0.4
"""

# Floor centred at local origin, 10 x 4; the region itself is translated by (20, 1, -5).
# Split: two 4 x 4 floors with a 6 m gap. Shared: two regions using one sub-resource.
LEVEL = """[gd_scene load_steps=8 format=3]

[ext_resource type="NavigationMesh" path="res://template.tres" id="1_tpl"]

[sub_resource type="PlaneMesh" id="PlaneMesh_long"]
size = Vector2(10, 4)

[sub_resource type="PlaneMesh" id="PlaneMesh_pad"]
size = Vector2(4, 4)

[sub_resource type="NavigationMesh" id="NavigationMesh_shared"]
agent_radius = 0.75

[sub_resource type="NavigationMesh" id="NavigationMesh_grid"]
filter_baking_aabb = AABB(0, -1, 0, 2048, 2, 2048)

[sub_resource type="NavigationMesh" id="NavigationMesh_groups"]
geometry_source_geometry_mode = 1

[sub_resource type="NavigationMesh" id="NavigationMesh_wrap"]
agent_radius = 32.0

[node name="Level" type="Node3D"]

[node name="Floor" type="NavigationRegion3D" parent="."]
transform = Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, 20, 1, -5)

[node name="Ground" type="MeshInstance3D" parent="Floor"]
mesh = SubResource("PlaneMesh_long")

[node name="Split" type="NavigationRegion3D" parent="."]
transform = Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 40)

[node name="A" type="MeshInstance3D" parent="Split"]
transform = Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, -5, 0, 0)
mesh = SubResource("PlaneMesh_pad")

[node name="B" type="MeshInstance3D" parent="Split"]
transform = Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, 5, 0, 0)
mesh = SubResource("PlaneMesh_pad")

[node name="Templated" type="NavigationRegion3D" parent="."]
transform = Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, -40)
navigation_mesh = ExtResource("1_tpl")

[node name="Ground" type="MeshInstance3D" parent="Templated"]
mesh = SubResource("PlaneMesh_long")

[node name="SharedA" type="NavigationRegion3D" parent="."]
transform = Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 80)
navigation_mesh = SubResource("NavigationMesh_shared")

[node name="Ground" type="MeshInstance3D" parent="SharedA"]
mesh = SubResource("PlaneMesh_long")

[node name="SharedB" type="NavigationRegion3D" parent="."]
navigation_mesh = SubResource("NavigationMesh_shared")

[node name="Off" type="NavigationRegion3D" parent="."]
enabled = false

[node name="Ground" type="MeshInstance3D" parent="Off"]
mesh = SubResource("PlaneMesh_long")

[node name="Empty" type="NavigationRegion3D" parent="."]

[node name="Grid" type="NavigationRegion3D" parent="."]
navigation_mesh = SubResource("NavigationMesh_grid")

[node name="Ground" type="MeshInstance3D" parent="Grid"]
mesh = SubResource("PlaneMesh_pad")

[node name="Groups" type="NavigationRegion3D" parent="."]
navigation_mesh = SubResource("NavigationMesh_groups")

[node name="Wrap" type="NavigationRegion3D" parent="."]
navigation_mesh = SubResource("NavigationMesh_wrap")

[node name="Plain" type="Node3D" parent="."]
"""

Y = 1.0  # world height of the Floor region


def _dist(a, b): return math.dist(a, b)


def check_navigation_3d(cfg: rah_build.Config, tmp: Path) -> None:
    from .protocol import protocol_snapshot

    project = fresh_fixture(tmp, "nav-project")
    for name, body in (("template.tres", TEMPLATE), ("level.tscn", LEVEL)):
        (project / name).write_text(body, encoding="utf-8", newline="\n")
    client = start_client(cfg, project, tmp / "nav-data", "nav")
    scene = "res://level.tscn"

    def call(tool, **args):
        return addons_call(client, tool, args)

    def history():
        return call("editor_history", scene=scene)

    def transactions():
        return [t["id"] for t in call("transaction_list")["transactions"]]

    def text():
        return (root / "level.tscn").read_bytes()

    def bake(node, save=None):
        args = dict(scene=scene, node=node)
        if save is not None:
            args["save"] = save
        position = history()["position"]
        data = call("navigation_bake_3d", **args)
        addons_require(data.get("scene") == scene and data.get("node") == node and data.get("history") == "scene"
                       and isinstance(data.get("vertex_count"), int) and data["vertex_count"] >= 3
                       and isinstance(data.get("polygon_count"), int) and data["polygon_count"] >= 1,
                       "navigation_bake_3d result differs for " + node)
        addons_require(isinstance(data.get("transaction"), dict) == (save is not False)
                       and history()["position"] == position + 1
                       and history()["unsaved"] is (save is False), "navigation_bake_3d save metadata differs")
        return data

    def path(node, start, end, tolerance=None):
        args = dict(scene=scene, node=node, start=list(start), end=list(end))
        if tolerance is not None:
            args["tolerance"] = tolerance
        data = call("navigation_path_3d", **args)
        pts = data.get("path")
        addons_require(isinstance(data.get("reachable"), bool) and isinstance(pts, list)
                       and all(isinstance(p, list) and len(p) == 3
                               and all(isinstance(v, (int, float)) and not isinstance(v, bool) for v in p) for p in pts)
                       and isinstance(data.get("distance"), (int, float)), "navigation_path_3d result shape differs")
        if len(pts) > 1:
            total = sum(_dist(pts[i], pts[i + 1]) for i in range(len(pts) - 1))
            addons_require(abs(total - data["distance"]) <= 1e-3 * max(1, total), "path distance differs from polyline")
        return data

    def refuse(tool, args, error, reason=None, *, protocol=False):
        before, steps, ids = protocol_snapshot(root), history(), transactions()
        if protocol:
            reply = client.request("tools/call", {"name": tool, "arguments": args})
            addons_require(reply.get("error", {}).get("code") == -32602, tool + " schema did not reject " + error)
        else:
            addons_call(client, tool, args, error=error, mentions=reason)
        addons_require(protocol_snapshot(root) == before and history() == steps and transactions() == ids,
                       tool + " refusal changed files or history: " + error)

    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        tools = {t["name"]: t["inputSchema"] for t in client.request("tools/list")["result"]["tools"]}
        bs, ps = tools["navigation_bake_3d"], tools["navigation_path_3d"]
        addons_require(set(bs["required"]) == {"scene", "node"} and bs["properties"]["save"]["default"] is True,
                       "navigation_bake_3d schema differs")
        addons_require(set(ps["required"]) == {"scene", "node", "start", "end"}
                       and ps["properties"]["tolerance"]["default"] == 0.5
                       and all(ps["properties"][k]["items"]["type"] == "number" for k in ("start", "end")),
                       "navigation_path_3d schema differs")
        call("scene_open", path=scene)
        call("scene_save", path=scene)
        pristine = text()

        # Unbaked, empty, disabled and non-region paths are refused before anything is baked.
        q = dict(scene=scene, node="Floor", start=[17, Y, -5], end=[23, Y, -5])
        refuse("navigation_path_3d", q, "bad_argument", "unbaked")
        refuse("navigation_path_3d", dict(q, node="Off"), "bad_argument", "disabled")
        refuse("navigation_path_3d", dict(q, node="Plain"), "bad_argument", "not_navigation_region")
        for node, reason in (("Empty", "empty_geometry"), ("Plain", "not_navigation_region"),
                             ("Grid", "grid_limit"), ("Groups", "source_mode"), ("Wrap", "bad_settings")):
            refuse("navigation_bake_3d", dict(scene=scene, node=node), "bad_argument", reason)
        refuse("navigation_bake_3d", dict(scene=scene, node="Missing"), "not_found")

        # Bake the translated floor; path along it is reachable in world coordinates.
        data = bake("Floor")
        baked = text()
        addons_require(baked != pristine and b"NavigationMesh" in baked, "bake did not persist a navigation mesh")
        r = path("Floor", (17, Y, -5), (23, Y, -5))
        addons_require(r["reachable"] and abs(r["distance"] - 6) <= 0.3
                       and _dist(r["path"][0], (17, Y, -5)) <= 0.5 and _dist(r["path"][-1], (23, Y, -5)) <= 0.5,
                       "translated region path differs")
        addons_require(all(abs(p[1] - Y) <= 0.5 and 14 <= p[0] <= 26 for p in r["path"]),
                       "path is not in world space")
        exact = path("Floor", r["path"][0], r["path"][-1], tolerance=0)
        addons_require(exact["reachable"] and exact["cell_mismatch"] is False, "exact endpoints refused")
        # A connected path can still miss a requested endpoint.
        r = path("Floor", (17, Y, -5), (60, Y, -5))
        addons_require(not r["reachable"] and r["reason"] == "off_mesh" and r["end_error"] > 0.5 and r["start_error"] <= 0.5,
                       "too-far end not reported")
        r = path("Floor", (60, Y, -5), (60, Y, -5), tolerance=100)
        addons_require(r["reachable"] and r.get("start_error", 0) > 30, "tolerance not honoured")

        # Reload, then revert exactly.
        call("scene_close", path=scene)
        call("scene_open", path=scene)
        addons_require(path("Floor", (17, Y, -5), (23, Y, -5))["reachable"], "bake did not survive reload")
        call("transaction_revert", id=data["transaction"]["id"])
        addons_require(text() == pristine, "bake revert not exact")
        call("scene_open", path=scene)
        refuse("navigation_path_3d", q, "bad_argument")

        # Disconnected pads: unreachable across the gap, reachable within one pad.
        bake("Split", save=False)
        addons_require(text() == pristine and history()["unsaved"] is True, "unsaved bake reached disk")
        r = path("Split", (-5, 0, 40), (5, 0, 40))  # reads the unsaved bake
        addons_require(not r["reachable"] and r.get("end_error", 0) > 0.5, "disconnected pads reported reachable")
        r = path("Split", (-5, 0, 40), (5, 0, 40), tolerance=100)
        addons_require(not r["reachable"] and r["reason"] == "partial", "tolerance hid a disconnected route")
        addons_require(path("Split", (-6, 0, 39), (-4, 0, 41))["reachable"], "same-pad path unreachable")
        # Isolation: Split's query never routes over Floor, and vice versa (Floor is unbaked now).
        refuse("navigation_path_3d", q, "bad_argument")
        call("editor_undo", scene=scene, save=True)
        addons_require(text() == pristine, "bake undo differs")
        refuse("navigation_path_3d", dict(q, node="Split", start=[-5, 0, 40], end=[5, 0, 40]), "bad_argument")
        call("editor_redo", scene=scene, save=True)
        addons_require(path("Split", (-6, 0, 39), (-4, 0, 41))["reachable"], "bake redo differs")
        call("editor_undo", scene=scene, save=True)
        addons_require(text() == pristine, "bake undo after redo differs")

        # External template and shared sub-resource: settings copied into a private mesh only.
        tpl = (root / "template.tres").read_bytes()
        bake("Templated")
        saved = text().decode("utf-8")
        addons_require((root / "template.tres").read_bytes() == tpl, "external template mutated")
        addons_require("cell_size = 0.2" in saved and "agent_radius = 0.4" in saved,
                       "template bake settings not carried over")
        templated = path("Templated", (-3, 0, -40), (3, 0, -40))
        addons_require(templated["reachable"] and templated["cell_mismatch"], "templated region path differs")
        bake("SharedA")
        refuse("navigation_path_3d", dict(q, node="SharedB", start=[0, 0, 0], end=[1, 0, 0]), "bad_argument")
        addons_require(text().count(b"agent_radius = 0.75") == 2, "expected two distinct meshes with shared settings")
        call("scene_close", path=scene)
        call("scene_open", path=scene)
        addons_require(path("SharedA", (-3, 0, 80), (3, 0, 80))["reachable"], "shared-copy bake lost on reload")
        bake("SharedA", save=False)
        call("editor_undo", scene=scene, save=False)
        addons_require(path("SharedA", (-3, 0, 80), (3, 0, 80))["reachable"], "undo lost the previous bake")

        # Argument refusals.
        good = dict(scene=scene, node="SharedA", start=[0, 0, 80], end=[1, 0, 80])
        for bad in ([0, 0], [0, 0, 0, 0], [1e30, 0, 0], [1e50, 0, 0]):
            refuse("navigation_path_3d", dict(good, start=bad), "bad_argument")
            refuse("navigation_path_3d", dict(good, end=bad), "bad_argument")
        for tol in (-1, 1e50):
            refuse("navigation_path_3d", dict(good, tolerance=tol), "bad_argument")
        for bad, label in ((["0", 0, 0], "string start"), ([True, 0, 0], "boolean start"),
                           ([None, 0, 0], "null start"), ({"x": 0}, "object start")):
            refuse("navigation_path_3d", dict(good, start=bad), label, protocol=True)
        refuse("navigation_path_3d", dict(good, tolerance="1"), "string tolerance", protocol=True)
        refuse("navigation_bake_3d", dict(scene=scene, node="Floor", save="yes"), "string save", protocol=True)
        refuse("navigation_bake_3d", dict(scene=scene, node="Floor", extra=1), "unknown argument", protocol=True)
        for key in ("scene", "node", "start", "end"):
            refuse("navigation_path_3d", {k: v for k, v in good.items() if k != key}, "missing " + key, protocol=True)
        addons_require((root / "template.tres").read_text(encoding="utf-8") == TEMPLATE,
                       "navigation refusals changed the template")
    finally:
        addons_require(client.close() == 0, "navigation client did not shut down")
