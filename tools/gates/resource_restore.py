"""A revert restores saved subresource values in memory too, so a later save cannot write the old edit back."""

from __future__ import annotations

from itertools import product
from pathlib import Path
import re

import rah_build

from .addons import addons_call, addons_require
from .common import fresh_fixture, initialize, start_client
from .parity import parity_sandbox_diagnostics
from .protocol import protocol_snapshot


SCENE, FONT, SUB = "res://sprites.tscn", "res://font.tres", "Swatch"
# (referenced by the open scene, saved mode, unrelated edit pending). Mode 0 is the default, so its file omits it.
CASES = tuple(product((True, False), (1, 0), (True, False)))


def _path(used: bool, mode: int, pending: bool) -> str:
    return f"res://{'used' if used else 'loose'}_{mode}_{'pending' if pending else 'clean'}.tres"


def _texture(mode: int) -> str:
    saved = f"interpolation_mode = {mode}\n" if mode else ""
    return (f'[gd_resource type="GradientTexture1D" format=3]\n\n[sub_resource type="Gradient" id="{SUB}"]\n{saved}\n'
            f'[resource]\ngradient = SubResource("{SUB}")\nwidth = 128\n')


def _scene() -> str:
    paths = [_path(*case) for case in CASES if case[0]]
    return ("[gd_scene format=3]\n\n"
            + "".join(f'[ext_resource type="Texture2D" path="{path}" id="{i}"]\n' for i, path in enumerate(paths))
            + '\n[node name="Sprites" type="Node2D"]\n'
            + "".join(f'\n[node name="Sprite{i}" type="Sprite2D" parent="."]\ntexture = ExtResource("{i}")\n'
                      for i in range(len(paths))))


def check_restored_subresources(cfg: rah_build.Config, tmp: Path) -> None:
    """Each case has its own texture file. The clean cases are the control for the pending font edit."""
    source, data = fresh_fixture(tmp, "resource-restore"), tmp / "resource-restore-data"
    files = {SCENE: _scene(), FONT: '[gd_resource type="LabelSettings" format=3]\n\n[resource]\nfont_size = 21\n',
             "res://unreferenced.tres": _texture(0),
             **{_path(*case): _texture(case[1]) for case in CASES}}
    for path, text in files.items():
        (source / path[6:]).write_bytes(text.encode())
    client = start_client(cfg, source, data, "resource-restore")

    def call(tool, **args):
        return addons_call(client, tool, args)

    def put(path, prop, value, **args):
        result = call("resource_set_property", path=path, property=prop, value=value, **args)
        addons_require(result["value"] == value, f"resource restore: {prop} edit returned another value")
        return result

    def live(path, prop, **args):
        props = call("property_list", resource=path, limit=1000, **args)["properties"]
        return next(p["value"] for p in props if p["name"] == prop)

    def check(used, mode, pending):
        path = _path(used, mode, pending)
        file, font = root / path[6:], root / FONT[6:]

        def texture(want_mode, width, label, name=None):
            """The file and the editor agree. A default is omitted from the file."""
            saved = dict(re.findall(r"^(interpolation_mode|width|resource_name) = (.+)$",
                                    file.read_text(encoding="utf-8"), re.M))
            want = {"width": str(width), **({"interpolation_mode": str(want_mode)} if want_mode else {}),
                    **({"resource_name": f'"{name}"'} if name else {})}
            addons_require(saved == want, f"resource restore {file.stem} {label}: file differs")
            addons_require((live(path, "interpolation_mode", sub_resource=SUB), live(path, "width")) ==
                           (want_mode, width), f"resource restore {file.stem} {label}: live value differs")

        def unrelated(size, label):
            """The font file still has its saved size, and only a pending edit keeps the project busy."""
            addons_require(b"font_size = 21\n" in font.read_bytes() and live(FONT, "font_size") == size,
                           f"resource restore {file.stem} {label}: unrelated edit differs")
            addons_require(call("editor_history", scene=SCENE)["global"]["unsaved"] is pending
                           and call("host_info")["upgrade_ready"] is not pending,
                           f"resource restore {file.stem} {label}: unrelated history differs")

        def save(prop, value, **args):
            """Saving the texture writes no other file."""
            before = protocol_snapshot(root)
            put(path, prop, value, **args)
            after = protocol_snapshot(root)
            addons_require({name for name in before.keys() | after.keys() if before.get(name) != after.get(name)} ==
                           {file.name}, f"resource restore {file.stem}: {prop} save changed other files")

        texture(mode, 128, "start")
        before = protocol_snapshot(root)
        edit = put(path, "interpolation_mode", 2, sub_resource=SUB)["transaction"]["id"]
        texture(2, 128, "edit")
        size = 33 if pending else 21
        if pending:
            put(FONT, "font_size", size, save=False)
        unrelated(size, "edit")

        call("transaction_revert", id=edit)
        addons_require(protocol_snapshot(root) == before, f"resource restore {file.stem}: restored bytes differ")
        texture(mode, 128, "revert")
        unrelated(size, "revert")
        if pending:
            # The font edit is still the latest action and steps without touching the texture.
            for tool, value in (("editor_undo", 21), ("editor_redo", size)):
                call(tool, scene=SCENE, resource=FONT, save=False)
                addons_require(live(FONT, "font_size") == value, f"resource restore {file.stem}: font {tool} differs")
                if tool == "editor_undo":
                    # The next action targets the old child. Selecting a different file still steps the global stack.
                    history = call("editor_history", scene=SCENE)
                    addons_call(client, "editor_undo", {"scene": SCENE, "resource": FONT}, error="conflict")
                    addons_require(call("editor_history", scene=SCENE) == history, "detached undo moved the cursor")
            addons_require(protocol_snapshot(root) == before, f"resource restore {file.stem}: font history wrote files")
            texture(mode, 128, "font history")

        # Save the root first, then the subresource. Neither may bring mode 2 back.
        save("width", 64)
        texture(mode, 64, "root save")
        save("resource_name", "Checked", sub_resource=SUB)
        texture(mode, 64, "child save", "Checked")
        unrelated(size, "texture saves")

        saved = file.read_bytes()
        call("scene_save", path=SCENE)
        addons_require(file.read_bytes() == saved and f"font_size = {size}\n".encode() in font.read_bytes()
                       and live(FONT, "font_size") == size and call("host_info")["upgrade_ready"],
                       f"resource restore {file.stem}: scene save differs")
        texture(mode, 64, "scene save", "Checked")
        if pending:
            put(FONT, "font_size", 21)

    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        call("scene_open", path=SCENE)
        call("scene_save", path=SCENE)
        for case in CASES:
            check(*case)

        # Neither an open scene nor a previous edit to the root holds this file in memory.
        path = "res://unreferenced.tres"
        before = protocol_snapshot(root)
        put(path, "interpolation_mode", 2, sub_resource=SUB, save=False)
        for tool, mode in (("editor_undo", 0), ("editor_redo", 2)):
            call(tool, scene=SCENE, resource=FONT, save=False)
            addons_require(live(path, "interpolation_mode", sub_resource=SUB) == mode,
                           f"unreferenced child {tool} differs")
        addons_require(protocol_snapshot(root) == before and not call("host_info")["upgrade_ready"],
                       "unreferenced child edit did not stay pending")
        call("scene_save", path=SCENE)
        addons_require(b"interpolation_mode = 2\n" in (root / path[6:]).read_bytes()
                       and call("host_info")["upgrade_ready"], "scene save lost an unreferenced child edit")
    finally:
        code = client.close()
    addons_require(code == 0, "resource restore client shutdown failed")
    problems = parity_sandbox_diagnostics(data, client.stderr, 1)
    addons_require(not problems, "resource restore diagnostics: " + str(problems))


def check_pending_subresources(cfg: rah_build.Config, tmp: Path) -> None:
    """A pending edit must survive losing its redo action and a rejected save of its own file."""
    source, data = fresh_fixture(tmp, "resource-pending"), tmp / "resource-pending-data"
    scene, retry = "res://main.tscn", "res://retry.tres"
    (source / "font.tres").write_bytes(b'[gd_resource type="LabelSettings" format=3]\n[resource]\nfont_size = 21\n')
    for name in ("child", "owner", "retry", "replace", "external"):
        (source / f"{name}.tres").write_bytes(_texture(1).encode())
    material = "res://paint.tres"
    (source / "paint.tres").write_bytes(
        b'[gd_resource type="StandardMaterial3D" format=3]\n'
        b'[ext_resource type="Texture2D" path="res://replace.tres" id="1"]\n'
        b'[resource]\nalbedo_texture = ExtResource("1")\n')
    client = start_client(cfg, source, data, "resource-pending",
                          env_overlay={"RAH_TEST_TOOLS": "1"}, test_tools=True)

    def call(tool, **args):
        return addons_call(client, tool, args)

    def value(path, prop, **args):
        props = call("property_list", resource=path, limit=1000, **args)["properties"]
        return next(p["value"] for p in props if p["name"] == prop)

    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        call("scene_open", path=scene)
        for name, prop, initial, edited, sub in (("child", "interpolation_mode", 1, 2, {"sub_resource": SUB}),
                                                 ("owner", "width", 128, 192, {})):
            path = f"res://{name}.tres"
            file = root / path[6:]
            call("resource_set_property", path=path, property=prop, value=edited, **sub)
            # Selecting another resource still steps the latest global action.
            call("editor_undo", scene=scene, resource=FONT, save=False)
            addons_require(value(path, prop, **sub) == initial and f"{prop} = {edited}\n".encode() in file.read_bytes()
                           and not call("host_info")["upgrade_ready"], f"pending {prop} undo differs")
            if sub:
                call("node_set_property", scene=scene, node="Label", property="text", value="Branch")
            else:
                call("resource_set_property", path=FONT, property="font_size", value=33, save=False)
                call("scene_save", path=scene)
                addons_require(b"font_size = 33\n" in (root / "font.tres").read_bytes(), "lost the font edit")
            addons_require(value(path, prop, **sub) == initial and f"{prop} = {initial}\n".encode() in file.read_bytes()
                           and call("host_info")["upgrade_ready"], f"discarding redo lost the {prop} undo")

        # A failed save of a clean texture must not make a later revert require discard.
        tx = call("resource_set_property", path=retry, property="width", value=150)["transaction"]
        call("resource_set_property", path=FONT, property="font_size", value=27, save=False)
        before = protocol_snapshot(root)
        call("rah_test_inject", point="after_handler")
        addons_call(client, "resource_set_property", {"path": retry, "property": "width", "value": 192},
                    error="invariant_failed")
        addons_require(protocol_snapshot(root) == before and value(retry, "width") == 150, "failed save changed texture")
        call("transaction_revert", id=tx["id"])
        addons_require(value(retry, "width") == 128 and value(FONT, "font_size") == 27
                       and b"font_size = 33\n" in (root / "font.tres").read_bytes(), "revert affected pending font")
        call("scene_save", path=scene)

        before = protocol_snapshot(root)
        call("resource_set_property", path=retry, property="interpolation_mode", value=2, sub_resource=SUB, save=False)
        overwrite = {"class": "GradientTexture2D", "overwrite": True}
        addons_call(client, "resource_create", dict(overwrite, path=retry), error="unsaved")
        position = call("editor_history", scene=scene)["global"]["position"]
        call("rah_test_inject", point="after_handler")
        addons_call(client, "resource_set_property", {"path": retry, "property": "width", "value": 192},
                    error="invariant_failed")
        for tool in ("editor_undo", "editor_redo"):
            call("rah_test_inject", point="after_handler")
            addons_call(client, tool, {"scene": scene, "resource": retry}, error="invariant_failed")
            addons_require(call("editor_history", scene=scene)["global"]["position"] == position,
                           f"rejected {tool} moved history")
        addons_require(protocol_snapshot(root) == before and not call("host_info")["upgrade_ready"],
                       "rejected owner save changed files or cleared the pending edit")
        call("script_write", path="res://scan.gd", source="extends Node\n")
        addons_require(value(retry, "interpolation_mode", sub_resource=SUB) == 2 and value(retry, "width") == 128,
                       "rejected owner save lost the child edit or kept the rejected change")
        call("scene_save", path=scene)
        saved = (root / "retry.tres").read_bytes()
        addons_require(b"interpolation_mode = 2\n" in saved and b"width = 128\n" in saved
                       and call("host_info")["upgrade_ready"], "retry did not save just the pending child edit")

        # The undo entry holds a reference to the old gradient, but the texture no longer uses it.
        call("resource_set_property", path=retry, property="gradient", value={"new": "Gradient"})
        before, history = protocol_snapshot(root), call("editor_history", scene=scene)
        addons_call(client, "property_list", {"resource": retry, "sub_resource": SUB}, error="not_found")
        addons_call(client, "resource_read", {"path": f"{retry}::{SUB}"}, error="not_found")
        addons_call(client, "resource_set_property", {"path": retry, "sub_resource": SUB,
                    "property": "interpolation_mode", "value": 1}, error="not_found")
        addons_require(protocol_snapshot(root) == before and call("editor_history", scene=scene) == history,
                       "a detached subresource edit changed history or files")

        # The saver can assign the same generated ID to successive gradients.
        generated = {}
        for ext in ("tres", "res"):
            path = f"res://generated.{ext}"
            new = {"new": "Gradient"}
            call("resource_create", path=path, **{"class": "GradientTexture1D"}, properties={"gradient": new})
            child = call("resource_read", path=path)["subresources"][0]["address"].split("::")[1]
            generated[path] = child
            mode = {"property": "interpolation_mode", "sub_resource": child}
            call("resource_set_property", path=path, **mode, value=2, save=False)
            replace = {"path": path, "property": "gradient", "value": new}
            call("rah_test_inject", point="after_handler")
            addons_call(client, "resource_set_property", replace, error="invariant_failed")
            addons_require(value(path, "interpolation_mode", sub_resource=child) == 2,
                           f"rejected replacement detached the pending child in {path}")
            call("scene_save", path=scene)
            call("resource_set_property", **replace)
            swapped = call("resource_read", path=path)["subresources"]
            addons_require(len(swapped) == 1 and swapped[0]["address"] == f"{path}::{child}"
                           and swapped[0]["properties"]["interpolation_mode"] == 0,
                           f"replacement did not reuse the saved child address in {path}")
            for tool, expected in (("editor_undo", 2), ("editor_undo", 0), ("editor_redo", 2)):
                call(tool, scene=scene, resource=path, save=False)
                addons_require(value(path, "interpolation_mode", sub_resource=child) == expected,
                               f"{tool} lost the original child in {path}")
            call("scene_save", path=scene)
            addons_require(call("host_info")["upgrade_ready"], f"generated child still pending in {path}")

        # A later edit keeps the replacement alive. Reloading in place cannot turn it back into the old class.
        path = "res://replace.tres"
        before = protocol_snapshot(root)
        edit = call("resource_create", path=path, **overwrite)["transaction"]["id"]
        call("resource_set_property", path=path, property="width", value=192)
        # This separate consumer is never opened in a scene. Keep its edit and its file link.
        call("resource_set_property", path=material, property="roughness", value=0.5, save=False)
        addons_require(value(material, "albedo_texture")["class"] == "GradientTexture2D", "wrong replacement")
        call("resource_set_property", path=FONT, property="font_size", value=44, save=False)
        call("transaction_revert", id=edit, cascade=True, discard=True)
        addons_require(protocol_snapshot(root) == before and call("resource_read", path=path)["class"] == "GradientTexture1D"
                       and value(path, "interpolation_mode", sub_resource=SUB) == 1, "revert kept the replacement class")
        call("resource_set_property", path=path, property="width", value=96)

        def check_link(expected, kind, roughness):
            texture = value(material, "albedo_texture")
            addons_require(texture["class"] == kind and texture["path"] == expected, "material lost its external texture")
            call("scene_save", path=scene)
            saved = (root / "paint.tres").read_text(encoding="utf8")
            addons_require(f'path="{expected}"' in saved and "albedo_texture = ExtResource(" in saved
                           and f"roughness = {roughness}\n" in saved, "saving embedded the displaced texture")

        check_link(path, "GradientTexture1D", 0.5)
        addons_require(b'type="GradientTexture1D"' in (root / "replace.tres").read_bytes()
                       and b"font_size = 44\n" in (root / "font.tres").read_bytes(), "replacement or font save differs")
        call("resource_set_property", path=material, property="roughness", value=0.75, save=False)
        call("resource_create", path=path, **overwrite)
        check_link(path, "GradientTexture2D", 0.75)

        # A property action can hold the displaced texture as its saved value.
        call("resource_set_property", path=material, property="albedo_texture", value=None)
        call("resource_set_property", path=material, property="albedo_texture", value={"resource": path})
        call("resource_create", path=path, **{"class": "GradientTexture1D", "overwrite": True})
        call("editor_undo", scene=scene, resource=material, save=False)
        addons_require(value(material, "albedo_texture") is None, "undo did not clear the assigned texture")
        call("editor_redo", scene=scene, resource=material, save=False)
        check_link(path, "GradientTexture1D", 0.75)

        # An incompatible replacement would silently clear a typed texture property.
        call("resource_set_property", path=material, property="roughness", value=0.25, save=False)
        before = protocol_snapshot(root)
        addons_call(client, "resource_create", {"path": path, "class": "Gradient", "overwrite": True}, error="conflict")
        addons_require(protocol_snapshot(root) == before, "incompatible overwrite wrote files")
        check_link(path, "GradientTexture1D", 0.25)
        texture = "res://other.tres"
        call("resource_create", path=texture, **{"class": "Gradient"})
        change = call("resource_create", path=texture, **overwrite)
        call("resource_set_property", path=material, property="albedo_texture", value={"resource": texture}, save=False)
        call("resource_set_property", path=texture, property="width", value=111, save=False)
        before = protocol_snapshot(root)
        addons_call(client, "transaction_revert", {"id": change["transaction"]["id"], "discard": True}, error="conflict")
        addons_require(protocol_snapshot(root) == before, "incompatible revert changed files")
        call("script_write", path="res://rescan.gd", source="extends Node\n")
        addons_require(value(texture, "width") == 111, "a scan after a refused revert discarded a pending edit")
        check_link(texture, "GradientTexture2D", 0.25)
        addons_require(b"width = 111\n" in (root / "other.tres").read_bytes(), "texture edit was not saved")

        # Simulate an external change with only the child held by history. Cover both ways drift is journaled.
        path, file = "res://external.tres", root / "external.tres"
        addons_require(file.resolve().is_relative_to(tmp.resolve()), "external edit escaped the fixture")
        for detect in ("transaction_list", "script_write"):
            call("resource_set_property", path=path, property="interpolation_mode", value=2, sub_resource=SUB)
            file.write_bytes(_texture(0).encode())
            if detect == "transaction_list":
                last = call(detect)["transactions"][0]
                addons_require(last["tool"] == "external" and last["changed"] == [path], "missing external change")
            else:
                call(detect, path="res://drift.gd", source="extends Node2D\n")
            addons_require(value(path, "interpolation_mode", sub_resource=SUB) == 0, f"{detect} kept a stale child")
    finally:
        addons_require(client.close() == 0, "pending resource client shutdown failed")
    first_stderr = client.stderr
    client = start_client(cfg, source, data, "resource-pending")
    try:
        initialize(client)
        for path, child in generated.items():
            addons_require(value(path, "interpolation_mode", sub_resource=child) == 2,
                           f"fresh editor lost the reattached child in {path}")
    finally:
        addons_require(client.close() == 0, "pending resource reader shutdown failed")
    problems = parity_sandbox_diagnostics(data, first_stderr + client.stderr, 2)
    addons_require(not problems, "pending resource diagnostics: " + str(problems))


def check_resource_links(cfg: rah_build.Config, tmp: Path) -> None:
    """History and subsequent saves must keep links to the current external file."""
    source, data = fresh_fixture(tmp, "resource-links"), tmp / "resource-links-data"
    scene, mat, prop = "res://main.tscn", "res://paint.tres", "albedo_texture"
    (source / "paint.tres").write_bytes(b'[gd_resource type="StandardMaterial3D" format=3]\n[resource]\n')
    for name in ("inline", "sheet", "left", "right", "key", "swatch"):
        (source / f"{name}.tres").write_bytes(_texture(1).encode())
    (source / "palette.gd").write_bytes(b"""@tool
extends Node

@export var color_sets: int
@export var named_sets: int
@export var colors: Array:
    set(value):
        colors = value
        color_sets += 1
@export var named: Dictionary:
    set(value):
        named = value
        named_sets += 1
@export var locked: bool:
    get:
        return colors.is_read_only() and named.is_read_only()
    set(enabled):
        if enabled:
            colors.make_read_only()
            named.make_read_only()

func _validate_property(property: Dictionary) -> void:
    if property.name == "color_sets" or property.name == "named_sets":
        property.usage = PROPERTY_USAGE_EDITOR
""")
    (source / "palette.tscn").write_bytes(
        b'[gd_scene format=3]\n[ext_resource type="Script" path="res://palette.gd" id="1"]\n'
        b'[ext_resource type="Texture2D" path="res://swatch.tres" id="2"]\n'
        b'[node name="Palette" type="Node"]\nscript = ExtResource("1")\n'
        b'colors = [ExtResource("2")]\nnamed = {"ink": ExtResource("2")}\nlocked = true\n')
    (source / "table.tres").write_bytes(
        b'[gd_resource type="Resource" format=3]\n[ext_resource type="Resource" path="res://key.tres" id="1"]\n'
        b'[resource]\nmetadata/table = {ExtResource("1"): ExtResource("1"), "other": 42}\n'
        b'metadata/nested = [{ExtResource("1"): 7}]\n')
    (source / "shared.tres").write_bytes(
        b'[gd_resource type="Resource" format=3]\n[ext_resource type="Script" path="res://shared.gd" id="1"]\n'
        b'[ext_resource type="Texture2D" path="res://key.tres" id="2"]\n[resource]\nscript = ExtResource("1")\n'
        b'first = [{ExtResource("2"): 7}]\nother = [{ExtResource("2"): 7}]\nlocks = true\n')
    (source / "shared.gd").write_bytes(b"""@tool
extends Resource

@export var first: Array
@export var other: Array
@export var second: Array
@export var table: Dictionary
@export_storage var retained: Array
@export var replay: Array:
    set(value):
        replay = value
        if retained.is_empty() and not replay.is_empty():
            replay[0] = first[0].keys()[0]
            retained = replay
@export var reunited: bool:
    get:
        return not retained.is_empty() and is_same(replay, retained) and is_same(replay[0], first[0].keys()[0])
@export var shared: bool:
    get:
        return is_same(first, second) and not first.is_empty() and is_same(table, first[0])
    set(enabled):
        second = first if enabled else []
        table = first[0] if enabled else {}
@export var separate: bool:
    get:
        return not first.is_empty() and not other.is_empty() and not is_same(first, other) and not is_same(first[0], other[0])
@export var locks: bool:
    get:
        return (first.is_read_only() and not first[0].is_read_only()
                and not other.is_empty() and not other.is_read_only() and other[0].is_read_only())
    set(enabled):
        if enabled:
            first.make_read_only()
            other[0].make_read_only()

func _validate_property(property: Dictionary) -> void:
    if property.name == "replay":
        property["class_name"] = "GradientTexture1D"
    if property.name == "reunited":
        # This reports live identity, which the file format does not store.
        property.usage = PROPERTY_USAGE_EDITOR
""")
    (source / "model.tscn").write_bytes(
        b'[gd_scene format=3]\n[ext_resource type="Texture2D" path="res://inline.tres" id="1"]\n'
        b'[sub_resource type="StandardMaterial3D" id="Mat"]\nalbedo_texture = ExtResource("1")\n'
        b'[node name="Box" type="MeshInstance3D"]\nmaterial_override = SubResource("Mat")\n')
    (source / "frames.tres").write_bytes(
        b'[gd_resource type="SpriteFrames" format=3]\n[ext_resource type="Texture2D" path="res://sheet.tres" id="1"]\n'
        b'[resource]\nanimations = [{"frames":[{"duration":1.0,"texture":ExtResource("1")}],'
        b'"loop":true,"name":&"default","speed":5.0}]\n')
    (source / "font.tres").write_bytes(b'[gd_resource type="FontVariation" format=3]\n[resource]\n')
    (source / "fallback.tres").write_bytes(
        b'[gd_resource type="FontVariation" format=3]\n[ext_resource type="Font" path="res://font.tres" id="1"]\n'
        b'[resource]\nfallbacks = Array[Font]([ExtResource("1")])\n')
    (source / "item.gd").write_bytes(b'class_name ItemData\nextends Resource\n')
    for name, kind, entries in (("list", "Array[ItemData]", '[ExtResource("2")]'),
                                ("index", "Dictionary[String, ItemData]", '{"key": ExtResource("2")}'),
                                ("lookup", "Dictionary[ItemData, int]", '{ExtResource("2"): 7}')):
        (source / f"{name}.gd").write_bytes(f"extends Resource\n@export var items: {kind}\n".encode())
        (source / f"{name}_item.tres").write_bytes(
            b'[gd_resource type="Resource" script_class="ItemData" format=3]\n'
            b'[ext_resource type="Script" path="res://item.gd" id="1"]\n[resource]\nscript = ExtResource("1")\n')
        (source / f"{name}.tres").write_bytes((
            f'[gd_resource type="Resource" format=3]\n[ext_resource type="Script" path="res://{name}.gd" id="1"]\n'
            f'[ext_resource type="Resource" path="res://{name}_item.tres" id="2"]\n'
            f'[resource]\nscript = ExtResource("1")\nitems = {entries}\n').encode())
    (source / "hold.tscn").write_bytes(
        b'[gd_scene format=3]\n[ext_resource type="Resource" path="res://index.tres" id="1"]\n'
        b'[ext_resource type="Resource" path="res://lookup.tres" id="2"]\n'
        b'[node name="Holder" type="Node"]\nmetadata/inventory = ExtResource("1")\nmetadata/lookup = ExtResource("2")\n')
    client = start_client(cfg, source, data, "resource-links", env_overlay={"RAH_TEST_TOOLS": "1"}, test_tools=True)

    def call(tool, **args):
        return addons_call(client, tool, args)

    def replace(path, kind):
        return call("resource_create", **{"path": path, "class": kind, "overwrite": True})

    def linked(owner, path):
        saved = (root / owner[6:]).read_text(encoding="utf-8")
        addons_require(f'path="{path}"' in saved and "ExtResource(" in saved and "[sub_resource type=\"Gradient" not in saved,
                       f"{owner} lost the external link to {path}")

    def texture(path, kind, owner=mat, **args):
        props = call("property_list", resource=owner, limit=1000, **args)["properties"]
        item = next(p["value"] for p in props if p["name"] == prop)
        addons_require(item and item.get("path") == path and item.get("class") == kind,
                       f"{owner} expected {path} ({kind}), got {item}")

    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        call("scene_open", path=scene)
        first, second = "res://left.tres", "res://right.tres"
        # The redo half of a refused undo can itself carry an obsolete texture.
        call("resource_set_property", path=mat, property=prop, value={"resource": first})
        call("resource_set_property", path=mat, property=prop, value={"resource": second})
        clean = (root / "paint.tres").read_bytes()
        replace(second, "GradientTexture2D")
        replace(first, "Gradient")
        history, before = call("editor_history", scene=scene)["global"], protocol_snapshot(root)
        for save in (True, False):
            addons_call(client, "editor_undo", {"scene": scene, "resource": mat, "save": save}, error="conflict")
            addons_require(protocol_snapshot(root) == before and call("editor_history", scene=scene)["global"] == history,
                           "refused undo changed history or saved files")
            texture(second, "GradientTexture2D")
        replace(first, "GradientTexture1D")
        call("scene_save", path=scene)
        addons_require((root / "paint.tres").read_bytes() == clean, "overwrite dirtied a clean material")
        call("editor_undo", scene=scene, resource=mat)
        texture(first, "GradientTexture1D")
        linked(mat, first)
        call("resource_set_property", path=mat, property=prop, value={"resource": second}, save=False)
        replace(second, "GradientTexture1D")
        call("rah_test_inject", point="after_handler")
        addons_call(client, "editor_undo", {"scene": scene, "resource": mat}, error="invariant_failed")
        texture(second, "GradientTexture1D")
        call("scene_save", path=scene)
        linked(mat, second)

        model = "res://model.tscn"
        call("resource_set_property", path=model, sub_resource="Mat", property=prop, value=None)
        replace("res://inline.tres", "GradientTexture2D")
        call("editor_undo", scene=model)
        texture("res://inline.tres", "GradientTexture2D", model, sub_resource="Mat")
        linked(model, "res://inline.tres")

        sheet, frames = "res://sheet.tres", "res://frames.tres"
        call("resource_set_property", path=frames, property="resource_name", value="Pending", save=False)
        replace(sheet, "GradientTexture2D")
        call("scene_save", path=scene)
        linked(frames, sheet)
        fallback = "res://fallback.tres"
        call("resource_set_property", path=fallback, property="resource_name", value="Pending", save=False)
        before = protocol_snapshot(root)
        for path, kind in ((FONT, "LabelSettings"), (sheet, "Gradient")):
            addons_call(client, "resource_create", {"path": path, "class": kind, "overwrite": True}, error="conflict")
        addons_require(protocol_snapshot(root) == before, "incompatible container replacement changed files")
        call("scene_save", path=scene)
        linked(fallback, FONT)
        linked(frames, sheet)

        # Both files are cached when the cascade restores the material
        # and its texture. The material sorts before the changed class.
        owner, source_path = "res://surface.tres", "res://texture.tres"
        replace(owner, "StandardMaterial3D")
        replace(source_path, "Gradient")
        tx = replace(source_path, "GradientTexture1D")["transaction"]
        call("resource_set_property", path=owner, property=prop, value={"resource": source_path})
        reversal = call("transaction_revert", id=tx["id"], cascade=True)["transaction"]
        for path in (source_path, owner):
            call("resource_set_property", path=path, property="resource_name", value="Held")
        call("resource_set_property", path=fallback, property="resource_name", value="Again", save=False)
        call("transaction_revert", id=reversal["id"], cascade=True, discard=True)
        texture(source_path, "GradientTexture1D", owner)
        call("resource_set_property", path=owner, property="roughness", value=0.5)
        linked(owner, source_path)
        call("scene_save", path=scene)

        # A key and its value can both point at the displaced object.
        table, key_path = "res://table.tres", "res://key.tres"
        for kind in ("GradientTexture1D", "GradientTexture2D"):
            call("resource_set_property", path=table, property="resource_name", value="Pending", save=False)
            if kind == "GradientTexture2D":
                # The first save recorded a Texture2D dependency. Replacing it
                # with a Gradient would change the saved table on reload.
                before = protocol_snapshot(root)
                addons_call(client, "resource_create", {"path": key_path, "class": "Gradient", "overwrite": True},
                            error="invariant_failed", mentions="table.tres")
                addons_require(protocol_snapshot(root) == before, "rejected key replacement changed files")
            replace(key_path, kind)
            call("resource_set_property", path=table, property="resource_name", value=kind)
            linked(table, key_path)
            saved = (root / "table.tres").read_text(encoding="utf-8")
            addons_require(saved.count("ExtResource(") == 3 and '"other": 42' in saved and '): 7' in saved,
                           "dictionary replacement lost an entry or embedded the old key")
            call("editor_undo", scene=scene, resource=table)
            linked(table, key_path)
            call("editor_redo", scene=scene, resource=table)
            addons_require((root / "table.tres").read_text(encoding="utf-8") == saved,
                           "dictionary links changed across undo and redo")

        # The alias relationship is live editor state. Equal contents alone
        # cannot tell whether two properties still share the same container.
        shared = "res://shared.tres"
        addons_require(call("script_validate", path="res://shared.gd")["scripts"][0]["valid"], "invalid alias fixture")

        def check_sharing(kind, enabled):
            props = call("property_list", resource=shared, limit=1000)["properties"]
            fields = {item["name"]: item["value"] for item in props if "value" in item}
            addons_require(fields["shared"] is enabled and fields["separate"] is True, "container identity changed")
            addons_require(fields["locks"] is True, "repair changed a container's read-only state")
            key = {"type": "Resource", "class": kind, "path": key_path}
            pairs = {"type": "Dictionary", "entries": [[key, 7]]}
            addons_require(fields["first"] == fields["other"] == [pairs], "nested resource keys differ")
            if enabled:
                addons_require(fields["second"] == [pairs] and fields["table"] == pairs, "shared key was displaced")
            return fields

        call("resource_set_property", path=shared, property="shared", value=True, save=False)
        check_sharing("GradientTexture2D", True)
        replace(key_path, "GradientTexture1D")
        check_sharing("GradientTexture1D", True)
        call("editor_undo", scene=scene, resource=shared, save=False)
        check_sharing("GradientTexture1D", False)
        call("editor_redo", scene=scene, resource=shared, save=False)
        check_sharing("GradientTexture1D", True)
        call("resource_set_property", path=shared, property="resource_name", value="Saved")
        check_sharing("GradientTexture1D", True)
        linked(shared, key_path)

        # Detach a real slot. Undo must restore the original alias without
        # relying on the fixture's shared setter to recreate it.
        def step(tool):
            call(tool, scene=scene, resource=shared, save=False)

        def detach(name, empty):
            call("resource_set_property", path=shared, property=name, value=empty, save=False)

        detach("second", [])
        check_sharing("GradientTexture1D", False)
        step("editor_undo")
        check_sharing("GradientTexture1D", True)
        for kind in ("GradientTexture2D", "GradientTexture1D"):
            step("editor_redo")
            replace(key_path, kind)
            check_sharing(kind, False)
            step("editor_undo")
            check_sharing(kind, True)

        # The table also aliases a nested dictionary. Then leave both
        # references to the array in history until separate undo steps.
        detach("table", {})
        replace(key_path, "GradientTexture2D")
        step("editor_undo")
        check_sharing("GradientTexture2D", True)
        detach("first", [])
        detach("second", [])
        replace(key_path, "GradientTexture1D")
        step("editor_undo")
        step("editor_undo")
        check_sharing("GradientTexture1D", True)

        # The first assignment keeps the do value in another property.
        # Redo must reconnect it without running the initializer again.
        call("resource_set_property", path=shared, property="replay", value=[None], save=False)
        addons_require(check_sharing("GradientTexture1D", True)["reunited"], "missing initial alias")
        step("editor_undo")
        replace(key_path, "GradientTexture2D")
        addons_require(not check_sharing("GradientTexture2D", True)["reunited"], "undo retained do value")
        history, before = call("editor_history", scene=scene)["global"], protocol_snapshot(root)
        addons_call(client, "editor_redo", {"scene": scene, "resource": shared, "save": False}, error="conflict")
        addons_require(protocol_snapshot(root) == before and call("editor_history", scene=scene)["global"] == history,
                       "incompatible redo changed history or files")
        replace(key_path, "GradientTexture1D")
        step("editor_redo")
        addons_require(check_sharing("GradientTexture1D", True)["reunited"], "redo split shared container")
        call("resource_set_property", path=shared, property="resource_name", value="Restored")
        check_sharing("GradientTexture1D", True)
        linked(shared, key_path)

        # A scene save must not attempt an in-place edit of a locked slot
        # or invoke its setter with a stale value before the repaired copy.
        palette, swatch = "res://palette.tscn", "res://swatch.tres"
        addons_require(call("script_validate", path="res://palette.gd")["scripts"][0]["valid"], "invalid palette")

        def palette_state(kind):
            props = call("property_list", scene=palette, node=".", limit=1000)["properties"]
            fields = {item["name"]: item["value"] for item in props if "value" in item}
            ink = {"type": "Resource", "class": kind, "path": swatch}
            addons_require(fields["locked"] and fields["colors"] == [ink] and fields["named"] == {"ink": ink},
                           "read-only scene containers lost their flags or texture")
            return fields["color_sets"], fields["named_sets"]

        counts = palette_state("GradientTexture1D")
        for kind in ("GradientTexture2D", "GradientTexture1D"):
            replace(swatch, kind)
            updated = palette_state(kind)
            addons_require(updated == (counts[0] + 1, counts[1] + 1),
                           f"expected one assignment per slot, counts changed from {counts} to {updated}")
            call("scene_save", path=palette)
            linked(palette, swatch)
            call("scene_close", path=palette)
            counts = palette_state(kind)

        # Neither the open scene nor the pending list accepts a plain Resource in an ItemData slot.
        call("scene_open", path="res://hold.tscn")
        call("resource_set_property", path="res://list.tres", property="resource_name", value="Pending", save=False)
        before = protocol_snapshot(root)
        addons_call(client, "resource_create", {"path": "res://lookup_item.tres", "class": "Gradient", "overwrite": True},
                    error="conflict")
        for name, key in (("list", 0), ("index", "key")):
            path = f"res://{name}_item.tres"
            addons_call(client, "resource_create", {"path": path, "class": "Gradient", "overwrite": True}, error="conflict")
            props = call("property_list", resource=f"res://{name}.tres", limit=1000)["properties"]
            items = next(p["value"] for p in props if p["name"] == "items")
            addons_require(items[key].get("path") == path, f"{name} lost its typed resource")
        addons_require(protocol_snapshot(root) == before, "typed container refusal wrote files")
        call("scene_save", path=scene)
        linked("res://list.tres", "res://list_item.tres")
        addons_require(call("host_info")["upgrade_ready"], "resource links left pending changes")
    finally:
        addons_require(client.close() == 0, "resource links client shutdown failed")
    problems = parity_sandbox_diagnostics(data, client.stderr, 1)
    addons_require(not problems, "resource link diagnostics: " + str(problems))


def check_nested_subresources(cfg: rah_build.Config, tmp: Path) -> None:
    """Read nested values again in a fresh editor, independently of the writer's cache."""
    source, data = fresh_fixture(tmp, "nested-restore"), tmp / "nested-restore-data"
    scene, binary, rack = "res://main.tscn", "res://style.res", "res://rack.tres"
    (source / "rack.tres").write_bytes(
        b'[gd_resource type="Resource" format=3]\n\n[sub_resource type="Gradient" id="Ink"]\n'
        b'interpolation_mode = 1\n\n[resource]\nmetadata/palette = [{"ink": SubResource("Ink")}]\n')
    (source / "font.tres").write_bytes(b'[gd_resource type="LabelSettings" format=3]\n[resource]\nfont_size = 21\n')
    (source / "tiles.tres").write_bytes(
        b'[gd_resource type="TileSet" format=3]\n[sub_resource type="TileMapPattern" id="Brush"]\n'
        b'resource_name = "Original"\ntile_data = PackedInt32Array(0, 0, 0)\n[resource]\npattern_0 = SubResource("Brush")\n')
    (source / "shader.tres").write_bytes(
        b'[gd_resource type="VisualShader" format=3]\n[sub_resource type="VisualShaderNodeFloatConstant" id="Level"]\n'
        b'constant = 0.25\n[resource]\nnodes/fragment/2/node = SubResource("Level")\nnodes/fragment/2/position = Vector2(1, 2)\n')
    blends = {"blend1.tres": "AnimationNodeBlendSpace1D", "blend2.tres": "AnimationNodeBlendSpace2D"}
    for name, kind in blends.items():
        (source / name).write_bytes((
            f'[gd_resource type="{kind}" format=3]\n[sub_resource type="AnimationNodeAnimation" id="Track"]\n'
            '[sub_resource type="LabelSettings" id="Hint"]\n[resource]\nblend_point_0/node = SubResource("Track")\n'
            'metadata/hint = SubResource("Hint")\n').encode())

    def call(tool, **args):
        return addons_call(client, tool, args)

    def contents(path):
        children = call("resource_read", path=path, max_depth=4)["subresources"]
        ids = {item["class"]: item["address"].split("::", 1)[1] for item in children}
        addons_require(len(ids) == len(children), f"duplicate child class in {path}")
        return ids

    def value(path, child, prop="interpolation_mode"):
        props = call("property_list", resource=path, sub_resource=child, limit=1000)["properties"]
        return next(p["value"] for p in props if p["name"] == prop)

    client = start_client(cfg, source, data, "nested-restore")
    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        call("scene_open", path=scene)
        texture = {"new": "GradientTexture1D", "properties": {"gradient": {"new": "Gradient"}}}
        call("resource_create", path=binary, **{"class": "StyleBoxTexture"}, properties={"texture": texture})
        cases = {path: contents(path) for path in (binary, rack)}
        for path, ids in cases.items():
            child, initial = ids["Gradient"], 0 if path == binary else 1
            spec = dict(path=path, sub_resource=child, property="interpolation_mode")
            before = protocol_snapshot(root)
            edit = call("resource_set_property", **spec, value=2)["transaction"]["id"]
            call("resource_set_property", path=FONT, property="font_size", value=33, save=False)
            call("transaction_revert", id=edit)
            addons_require(protocol_snapshot(root) == before and contents(path) == ids and value(path, child) == initial,
                           f"nested restore differs for {path}")
            call("resource_set_property", **spec, value=1 - initial, save=False)
            if path == binary:
                call("resource_set_property", path=path, sub_resource=ids["GradientTexture1D"],
                     property="width", value=64, save=False)
            call("scene_save", path=scene)
            addons_require(call("host_info")["upgrade_ready"], "nested save left pending changes")
            call("resource_set_property", path=FONT, property="font_size", value=21)

        # These owners append children by index. A second assignment to the same index cannot replace them.
        indexed = (("res://tiles.tres", "Brush", "resource_name", "Original", "Changed"),
                   ("res://shader.tres", "Level", "constant", 0.25, 0.75))
        for path, child, prop, initial, edited in indexed:
            call("resource_set_property", path=path, property="resource_name", value="Holder")
            before = protocol_snapshot(root)
            edit = call("resource_set_property", path=path, sub_resource=child, property=prop, value=edited)
            addons_require(value(path, child, prop) == edited, f"could not edit {child}")
            call("resource_set_property", path=FONT, property="font_size", value=33, save=False)
            call("transaction_revert", id=edit["transaction"]["id"])
            addons_require(protocol_snapshot(root) == before and value(path, child, prop) == initial,
                           f"indexed child {child} still has the reverted edit")
            call("resource_set_property", path=path, property="resource_name", value="Saved")
            call("scene_save", path=scene)
            call("resource_set_property", path=FONT, property="font_size", value=21)

        for name, kind in blends.items():
            path = "res://" + name
            empty = call("resource_create", path=path, overwrite=True, **{"class": kind})
            call("resource_set_property", path=path, property="resource_name", value="Empty")
            call("resource_set_property", path=FONT, property="font_size", value=33, save=False)
            full = call("transaction_revert", id=empty["transaction"]["id"], cascade=True, discard=True)
            addons_require(set(contents(path).values()) == {"Track", "Hint"}, "missing blend point or metadata")
            call("transaction_revert", id=full["transaction"]["id"], cascade=True, discard=True)
            addons_require(not contents(path), "blank blend space kept a point or metadata")
            call("resource_set_property", path=path, property="resource_name", value="Saved")
            call("scene_save", path=scene)
            call("resource_set_property", path=FONT, property="font_size", value=21)
    finally:
        addons_require(client.close() == 0, "nested writer shutdown failed")
    first_stderr = client.stderr
    client = start_client(cfg, source, data, "nested-restore")
    try:
        initialize(client)
        for path, ids in cases.items():
            addons_require(contents(path) == ids and value(path, ids["Gradient"]) == (1 if path == binary else 0),
                           f"nested save lost its gradient in {path}")
        for path, child, prop, initial, _ in indexed:
            addons_require(value(path, child, prop) == initial, f"owner save restored the old edit on {child}")
        for name in blends:
            addons_require(not contents("res://" + name), "saving restored a removed point or metadata")
        children = call("resource_read", path=binary, max_depth=4)["subresources"]
        texture = next(item for item in children if item["class"] == "GradientTexture1D")
        addons_require(texture["properties"]["width"] == 64, "nested save lost the texture width")
    finally:
        addons_require(client.close() == 0, "nested reader shutdown failed")
    problems = parity_sandbox_diagnostics(data, first_stderr + client.stderr, 2)
    addons_require(not problems, "nested restore diagnostics: " + str(problems))
