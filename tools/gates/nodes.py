"""Nodes (M2b) gate: node operations, refusals, undo and exact transaction restores."""

from __future__ import annotations

from pathlib import Path
import json
import re

import rah_build  # noqa: E402

from .common import REPO, canonical, fresh_fixture, initialize, record, start_client
from .protocol import protocol_error_code, protocol_error_details, protocol_has_path, protocol_snapshot
from .edit import edit_action_names, edit_transaction_problems

M2B_NODE_TOOLS = tuple("node_" + op for op in ("add", "instance", "rename", "reparent", "delete"))

NODES_CASE_IDS = (
    "plain-add-node", "plain-add-explicit-name", "plain-instance-index-one",
    "types-add-script-class", "types-add-plugin-type", "nodepaths-rename-target",
    "animated-rename-sprite", "animated-delete-remove-tracks", "transforms-2d-keep",
    "transforms-3d-keep", "transforms-control-into-container",
    "instanced-add-under-editable-child", "inherited-add-under-base",
    "inherited-rename-own", "inherited-reparent-own-deep",
    "instanced-rename-foreign-refused", "inherited-rename-base-refused",
    "inherited-delete-base-refused", "inherited-delete-root-refused",
    "types-add-abstract-refused", "cyclic-instance-ancestor-refused",
    "cyclic-instance-self-refused",
)


def nodes_cases() -> list[dict]:
    catalogue = json.loads((REPO / "tests/differential/cases.json").read_text(encoding="utf-8"))
    by_id = {case["id"]: case for case in catalogue["cases"]}
    cases = [by_id[name] for name in NODES_CASE_IDS]
    # Additional guards use existing fixture nodes; no fixture mutation is needed.
    for op, args, error, reason in (
        ("delete", {"nodes": ["."]}, "not_editable", "root"),
        ("instance", {"paths": []}, "bad_argument", None),
        ("instance", {"paths": ["res://child.tscn"], "index": -2}, "bad_argument", None),
        ("instance", {"paths": ["res://child.tscn"], "index": 999}, "bad_argument", None),
        ("reparent", {"nodes": ["Label"], "new_parent": ".", "index": -2}, "bad_argument", None),
        ("reparent", {"nodes": ["Label"], "new_parent": ".", "index": 999}, "bad_argument", None),
        ("add", {"type": "RAHMissingNodeType"}, "not_found", None),
        ("add", {"type": "EditorPlugin"}, "bad_argument", None),
        ("add", {"type": "EditorGateThingy"}, "bad_argument", None),
    ):
        cases.append(dict(scene="res://plain.tscn", operation=op, arguments=args,
                          expected=error, expected_reason=reason))
    for op, args in (
        ("rename", {"node": "Child/Sprite2D", "name": "Renamed"}),
        ("delete", {"nodes": ["Child/Sprite2D"]}),
        ("reparent", {"nodes": ["Child/Sprite2D"], "new_parent": "."}),
    ):
        cases.append(dict(scene="res://instanced.tscn", operation=op, arguments=args,
                          expected="not_editable", expected_reason="foreign"))
    cases.append(dict(scene="res://inherited.tscn", operation="reparent",
                      arguments={"nodes": ["Inherited1"], "new_parent": "Inherited2"},
                      expected="not_editable", expected_reason="inherited"))
    cases.append(dict(scene="res://unique_names.tscn", operation="rename",
                      arguments={"node": "Other", "name": "%Other"}, expected="ok", unique_only=True))
    cases.insert(0, dict(scene="res://plain.tscn", operation="instance",
                         arguments={"paths": ["res://gate_broken_child.tscn"]},
                         expected="load_failed", same_process=True))
    return cases


def nodes_prepare_fixture(project: Path) -> None:
    """Seed refusal inputs before import and transaction baseline capture."""
    # An empty PackedScene loads but has no root to instantiate.
    (project / "gate_broken_base.tscn").write_text(
        '[gd_scene format=3]\n', encoding="utf-8")
    (project / "gate_broken_child.tscn").write_text(
        '[gd_scene load_steps=2 format=3]\n\n'
        '[ext_resource type="PackedScene" path="res://gate_broken_base.tscn" id="1"]\n\n'
        '[node name="BrokenChild" instance=ExtResource("1")]\n', encoding="utf-8")


def nodes_history_state(data: dict) -> tuple:
    if (not isinstance(data.get("actions"), list) or type(data.get("position")) is not int
            or type(data.get("unsaved")) is not bool):
        raise RuntimeError("history fields unavailable")
    return data["actions"], data["position"], data["unsaved"]


def nodes_descriptor_problems(tools: dict) -> list[str]:
    problems = []
    for name in M2B_NODE_TOOLS:
        if name not in tools:
            problems.append("missing tool " + name)
            continue
        annotations = tools[name].get("annotations", {})
        if annotations.get("readOnlyHint") is not False:
            problems.append(name + " read-only annotation differs")
        if annotations.get("destructiveHint") is not (name == "node_delete"):
            problems.append(name + " destructive annotation differs")
    return problems


def nodes_transform_equal(before, after) -> bool:
    """Compare encoded transform components with serialization/float tolerance."""
    if not isinstance(before, dict) or not isinstance(after, dict):
        return False
    if before.get("type") != after.get("type") or before.get("type") not in {"Transform2D", "Transform3D"}:
        return False
    pattern = r"[-+]?(?:[0-9]*\.)?[0-9]+(?:[eE][-+]?[0-9]+)?"
    a = [float(n) for n in re.findall(pattern, before.get("text", "").partition("(")[2])]
    b = [float(n) for n in re.findall(pattern, after.get("text", "").partition("(")[2])]
    return bool(a) and len(a) == len(b) and all(abs(x-y) <= 1e-4 * max(1, abs(x), abs(y)) for x, y in zip(a, b))

NUMBER = re.compile(r"[-+]?(?:[0-9]*\.)?[0-9]+(?:[eE][-+]?[0-9]+)?")


def nodes_structure_equal(a, b) -> bool:
    """Compare scene_read structures, allowing float noise inside value text forms."""
    if isinstance(a, dict) and isinstance(b, dict):
        return a.keys() == b.keys() and all(nodes_structure_equal(a[k], b[k]) for k in a)
    if isinstance(a, list) and isinstance(b, list):
        return len(a) == len(b) and all(nodes_structure_equal(x, y) for x, y in zip(a, b))
    if isinstance(a, str) and isinstance(b, str) and a != b:
        if NUMBER.sub("#", a) != NUMBER.sub("#", b):
            return False
        xs = [float(n) for n in NUMBER.findall(a)]
        ys = [float(n) for n in NUMBER.findall(b)]
        return len(xs) == len(ys) and all(abs(x - y) <= 1e-4 * max(1, abs(x), abs(y)) for x, y in zip(xs, ys))
    if isinstance(a, float) or isinstance(b, float):
        return isinstance(a, (int, float)) and isinstance(b, (int, float)) and abs(a - b) <= 1e-4 * max(1, abs(a), abs(b))
    return a == b


def gate_nodes(cfg: rah_build.Config, tmp: Path) -> None:
    """Exercise real tools; all diagnostics are fixed labels, never server values."""
    problems = []
    c = None
    project = fresh_fixture(tmp, "nodes-project", "differential")
    nodes_prepare_fixture(project)
    fixture = protocol_snapshot(project)

    def check(ok, message):
        if not ok:
            problems.append(message)

    try:
        c = start_client(cfg, project, tmp / "nodes-data", "gate-nodes")
        initialize(c)
        listing = c.request("tools/list", timeout=900)
        check(not protocol_has_path(listing), "tool listing leaks path")
        tools = {t["name"]: t for t in listing.get("result", {}).get("tools", [])}
        problems.extend(nodes_descriptor_problems(tools))
        required = M2B_NODE_TOOLS + ("host_info", "scene_open", "scene_save", "scene_read",
                                    "node_get_property", "editor_history", "editor_undo",
                                    "editor_redo", "transaction_revert", "check_invariants")
        for name in required:
            if name not in tools and name not in M2B_NODE_TOOLS:
                problems.append("missing tool " + name)
        if any(name not in tools for name in required):
            return

        def call(name, arguments=None, error=None):
            reply = c.request("tools/call", {"name": name, "arguments": arguments or {}},
                              timeout=900 if name == "host_info" else 120)
            check(not protocol_has_path(reply, name == "host_info"), "tool reply leaks path")
            result = reply.get("result", {})
            if error:
                check("error" not in reply and result.get("isError") is True
                      and protocol_error_code(result) == error, "refusal code differs")
                return protocol_error_details(result)
            if "error" in reply or result.get("isError") is True:
                problems.append(name + " call failed")
                raise RuntimeError("node call failed")
            data = result.get("structuredContent")
            if not isinstance(data, dict):
                raise RuntimeError("node result unavailable")
            return data

        info = call("host_info")
        value = info.get("project", {}).get("path")
        if (info.get("ready") is not True or not isinstance(value, str)
                or not Path(value).is_dir() or canonical(value) == canonical(project)):
            raise RuntimeError("node workspace unavailable")
        workspace = Path(value)
        initial = protocol_snapshot(workspace)
        check(all(initial.get(p) == digest for p, digest in fixture.items()), "import changed fixture")
        check(all(p.endswith((".uid", ".import")) for p in initial.keys() - fixture.keys()),
              "import added unexpected files")

        def write(name, args):
            before = protocol_snapshot(workspace)
            data = call(name, args)
            problems.extend(edit_transaction_problems(data, before, protocol_snapshot(workspace)))
            return data

        def saved(scene):
            return {n["path"]: n for n in call("scene_read", {"path": scene}).get("nodes", [])}

        def live(scene, node, prop):
            data = call("node_get_property", {"scene": scene, "node": node, "property": prop})
            if "value" not in data:
                raise RuntimeError("live value unavailable")
            return data["value"]

        for case in nodes_cases():
            scene, op = case["scene"], case["operation"]
            args = {"scene": scene, **case["arguments"]}
            args.pop("save", None)  # Exercise the default-save contract.
            write("scene_open", {"path": scene})
            if case["expected"] != "ok":
                history_before = nodes_history_state(call("editor_history", {"scene": scene}))
                pid = call("host_info").get("pid") if case.get("same_process") else None
                before = protocol_snapshot(workspace)
                details = call("node_" + op, args, case["expected"])
                check(nodes_history_state(call("editor_history", {"scene": scene})) == history_before,
                      "refusal changed editor history")
                if case.get("same_process"):
                    check(type(pid) is int and pid > 0 and call("host_info").get("pid") == pid,
                          "broken inheritance changed sandbox process")
                check(protocol_snapshot(workspace) == before, "refusal changed workspace")
                if case.get("expected_reason"):
                    check(details.get("reason") == case["expected_reason"], "refusal reason differs")
                continue

            # Establish previously saved bytes, avoiding handwritten-vs-serializer formatting.
            # The original post-import baseline remains untouched in the transaction store.
            write("scene_save", {"path": scene})
            before = protocol_snapshot(workspace)
            old_nodes = saved(scene)
            history = call("editor_history", {"scene": scene})
            transform = None
            if case.get("id") in {"transforms-2d-keep", "transforms-3d-keep"}:
                transform = live(scene, args["nodes"][0], "global_transform")
            data = write("node_" + op, args)
            after = protocol_snapshot(workspace)
            check(before != after and isinstance(data.get("transaction"), dict), "node operation lacks transaction")
            nodes = saved(scene)
            check(data.get("scene") == scene, "result scene differs")
            # Every node operation, including a unique-name-only rename, records in the scene's
            # history (checked against the editor in M2b; the research note expected global).
            check(data.get("history") == "scene", "result history differs")
            next_history = call("editor_history", {"scene": scene})
            check(next_history.get("actions") != history.get("actions")
                  and bool(edit_action_names(next_history)), "scene history unchanged")
            if case.get("unique_only"):
                check(live(scene, "Other", "unique_name_in_owner") is True
                      and nodes.get("Other", {}).get("unique_name") is True, "unique rename flag differs")
            if op in {"add", "instance"}:
                added = set(nodes) - set(old_nodes)
                check(bool(added), "created node missing from save")
                if added:
                    node = data.get("node") if op == "add" else data.get("nodes", [None])[0]
                    check(node in added, "result created node differs")
                    if node not in added:
                        raise RuntimeError("created node unavailable")
                    if op == "add":
                        check(data.get("name") == nodes[node].get("name")
                              and data.get("type") == nodes[node].get("type")
                              and data.get("script") == nodes[node].get("script")
                              and isinstance(data.get("created_properties"), list), "add result differs")
                    else:
                        check(data.get("paths") == args["paths"], "instance result paths differ")
                    check(live(scene, node, "name") == nodes[node].get("name"), "created live name differs")
                    if op == "instance":
                        check(nodes[node].get("instance") == args["paths"][0], "instance source differs")
                        if args.get("index", -1) >= 0:
                            siblings = [p for p, n in nodes.items() if n.get("parent") == args.get("parent", ".")]
                            check(node in siblings and siblings.index(node) == args["index"],
                                  "instance sibling index differs")
                    elif args["type"] in {"Hero", "Thingy"}:
                        script = "res://custom_types/hero.gd" if args["type"] == "Hero" else "res://addons/rah_ct/thingy.gd"
                        check(nodes[node].get("script") == script, "custom type script differs")
                    else:
                        check(nodes[node].get("type") == args["type"], "created type differs")
                    if args.get("name"):
                        check(nodes[node].get("name") == args["name"], "explicit name differs")
            elif op == "rename" and not case.get("unique_only"):
                target = args["node"].rsplit("/", 1)
                new = (target[0] + "/" if len(target) == 2 else "") + args["name"]
                check(data.get("node") == new and data.get("previous") == args["node"]
                      and data.get("name") == args["name"] and data.get("changed") is True,
                      "rename result differs")
                check(new in nodes and args["node"] not in nodes, "renamed saved node differs")
                check(live(scene, new, "name") == args["name"], "renamed live name differs")
                if case.get("id") == "nodepaths-rename-target":
                    expected = {"type": "NodePath", "text": 'NodePath("../Renamed")'}
                    check(nodes.get("Remote", {}).get("properties", {}).get("remote_path") == expected,
                          "saved NodePath not fixed")
                    check(live(scene, "Remote", "remote_path") == expected, "live NodePath not fixed")
            elif op == "reparent":
                new = args["new_parent"] + "/" + args["nodes"][0].rsplit("/", 1)[-1]
                check(data.get("nodes") == [new] and data.get("previous") == args["nodes"]
                      and data.get("changed") is True, "reparent result differs")
                check(new in nodes and args["nodes"][0] not in nodes, "reparent saved node differs")
                check(live(scene, new, "name") == new.rsplit("/", 1)[-1], "reparent live node differs")
                if transform is not None:
                    check(nodes_transform_equal(transform, live(scene, new, "global_transform")),
                          "global transform changed")
                if case.get("id") == "transforms-control-into-container":
                    check(live(scene, new, "layout_mode") == 2, "container layout not applied")
                    check(nodes.get(new, {}).get("properties", {}).get("layout_mode") == 2,
                          "container layout not saved")
            elif op == "delete":
                check(data.get("removed") == args["nodes"], "delete result differs")
                check(all(n not in nodes for n in args["nodes"]), "deleted node remains saved")
                call("node_get_property", {"scene": scene, "node": args["nodes"][0], "property": "name"}, "not_found")
            if case.get("id") in {"animated-rename-sprite", "animated-delete-remove-tracks"}:
                text = (workspace / "animated.tscn").read_text(encoding="utf-8")
                check('NodePath("Sprite:position")' not in text, "old animation track remains saved")
                check('NodePath("Group/Sub:modulate")' in text, "unrelated animation track lost")
                check(data.get("animation_tracks") == ("renamed" if op == "rename" else "removed"),
                      "animation track policy differs")
                if op == "rename":
                    check('NodePath("Renamed:position")' in text, "renamed animation track missing")
            # Editor undo re-serializes the scene, so it is checked structurally (with float
            # tolerance); byte-exact restores are transaction_revert's job, checked below.
            write("editor_undo", {"scene": scene})
            undone = protocol_snapshot(workspace)
            check(undone != after, "undo changed no file")
            check(nodes_structure_equal(saved(scene), old_nodes), "undo saved nodes differ")
            if case.get("unique_only"):
                check(live(scene, "Other", "unique_name_in_owner") is False, "undo live unique flag differs")
            elif op in {"add", "instance"}:
                for node in added:
                    call("node_get_property", {"scene": scene, "node": node, "property": "name"}, "not_found")
            else:
                original = args["node"] if op == "rename" else args["nodes"][0]
                check(live(scene, original, "name") == original.rsplit("/", 1)[-1],
                      "undo live node differs")
            write("editor_redo", {"scene": scene})
            check(protocol_snapshot(workspace) != undone, "redo changed no file")
            check(nodes_structure_equal(saved(scene), nodes), "redo saved nodes differ")
            if case.get("unique_only"):
                check(live(scene, "Other", "unique_name_in_owner") is True, "redo live unique flag differs")
            elif op == "delete":
                call("node_get_property", {"scene": scene, "node": args["nodes"][0], "property": "name"}, "not_found")
            else:
                restored = (sorted(added)[0] if added else ".") if op in {"add", "instance"} else new
                check(live(scene, restored, "name") == nodes.get(restored, {}).get("name"),
                      "redo live node differs")
            write("transaction_revert", {"to": 0})
            check(protocol_snapshot(workspace) == initial, "revert bytes differ")
        # Write directly to the hand-written scene, without a preparatory save.
        scene = "res://nodepaths.tscn"
        report = call("check_invariants", {"paths": [scene]})
        check(report.get("valid") is False and any(
            f.get("path") == scene and f.get("valid") is False and f.get("errors")
            for f in report.get("files", [])), "baseline violation unavailable")
        write("scene_open", {"path": scene})
        data = write("node_rename", {"scene": scene, "node": "Target", "name": "BaselineRenamed"})
        check(isinstance(data.get("transaction"), dict)
              and live(scene, "BaselineRenamed", "name") == "BaselineRenamed",
              "baseline write did not succeed")
        restored = write("transaction_revert", {"to": 0})
        warnings = restored.get("invariant_warnings", {})
        check(isinstance(warnings, dict) and any(
            f.get("path") == scene and f.get("valid") is False and f.get("errors")
            for f in warnings.get("files", [])), "revert lacks baseline invariant warnings")
        check(protocol_snapshot(workspace) == initial, "final revert bytes differ")
    except Exception:  # Never report exception text containing machine or server values.
        problems.append("inconclusive: nodes gate operation failed")
    finally:
        if c is not None:
            try:
                check(c.close() == 0, "nodes launcher shutdown failed")
            except Exception:
                problems.append("nodes shutdown cleanup failed")
        record("nodes", not problems, "; ".join(problems) if problems else
               "node operations, refusals, histories and byte restoration match")
