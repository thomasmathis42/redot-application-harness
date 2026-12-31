"""Source reloads must protect editor changes and keep inherited scripts usable."""

from __future__ import annotations

from pathlib import Path
import hashlib
import struct

import rah_build

from .addons import addons_call, addons_require
from .common import fresh_fixture, initialize, start_client
from .parity import parity_sandbox_diagnostics
from .protocol import protocol_snapshot


MAIN, LIVE = "res://main.tscn", "res://live.tscn"
SHADER = "shader_type canvas_item;\nvoid fragment() { COLOR = vec4(1.0); }\n"
MATERIAL = """[gd_resource type="ShaderMaterial" load_steps=2 format=3]

[ext_resource type="Shader" path="res://effect.gdshader" id="1"]

[resource]
shader = ExtResource("1")
"""
SCRIPT = "extends Node2D\n@export var amount := 5\n"
KIT = """class_name Kit
extends RefCounted
trait Bonus:
    @export var charges := 3
"""
INLINE = """[gd_scene load_steps=2 format=3]

[sub_resource type="GDScript" id="Actor"]
script/source = "extends Node2D
uses Kit.Bonus
"

[node name="Actor" type="Node2D"]
script = SubResource("Actor")
charges = 19
"""
PAINT = "extends Resource\n@export var gradient: Gradient\n@export var amount := 5\n"
PALETTE = """[gd_resource type="Resource" load_steps=3 format=3]

[ext_resource type="Script" path="res://paint.gd" id="1"]

[sub_resource type="Gradient" id="Stripe"]
interpolation_mode = 1

[resource]
script = ExtResource("1")
gradient = SubResource("Stripe")
"""
HOLDER = """[gd_scene load_steps=2 format=3]

[ext_resource type="Resource" path="res://palette.tres" id="1"]

[node name="Holder" type="Node2D"]
metadata/paint = ExtResource("1")
"""
PREFAB = """[gd_scene load_steps=3 format=3]
[ext_resource type="Script" path="res://pilot.gd" id="1"]
[sub_resource type="BoxMesh" id="Box"]

[node name="Prefab" type="Node3D"]
script = ExtResource("1")

[node name="Body" type="MeshInstance3D" parent="."]
mesh = SubResource("Box")
"""
LEVEL = """[gd_scene load_steps=2 format=3]
[ext_resource type="PackedScene" path="res://prefab.tscn" id="1"]

[node name="Level" type="Node3D"]
[node name="Prop" parent="." instance=ExtResource("1")]
"""
INNER = """extends RefCounted
class Part extends Node3D:
    @export var charges := 3
"""
PART = """[gd_scene load_steps=2 format=3]
[ext_resource type="Script" path="res://part.gd" id="1"]

[node name="Part" type="Node3D"]
script = ExtResource("1")
charges = 47
"""
SPATIAL = "shader_type spatial;\nvoid fragment() { ALBEDO = vec3(0.3); }\n"
# One named surface, in the ArrayMesh format saved by the pinned editor.
TRIANGLE = """[gd_resource type="ArrayMesh" load_steps=3 format=3]

[ext_resource type="Shader" path="res://face.gdshader" id="1"]

[sub_resource type="ShaderMaterial" id="Paint"]
shader = ExtResource("1")

[resource]
resource_name = "Triangle"
_surfaces = [{
"aabb": AABB(0, 0, 0, 1, 1, 1e-05),
"format": 34359738369,
"material": SubResource("Paint"),
"primitive": 3,
"vertex_count": 3,
"vertex_data": PackedByteArray(%s)
}]
""" % ", ".join(map(str, struct.pack("<9f", 0, 0, 0, 0, 1, 0, 1, 0, 0)))


def check_source_edits(cfg: rah_build.Config, tmp: Path) -> None:
    """The scene reaches its shader only through a material, and live.gd only through an unsaved attachment."""
    source, data = fresh_fixture(tmp, "source-edits"), tmp / "source-edits-data"
    for name, text in (("effect.gdshader", SHADER), ("effect.tres", MATERIAL), ("live.gd", SCRIPT),
                       ("kit.gd", KIT), ("runner.gd", "extends Node2D\nuses Kit.Bonus\n"),
                       ("inline.tscn", INLINE), ("widget.gd", 'extends "outer.gd".Widget\n'),
                       ("outer.gd", "extends RefCounted\nclass Widget extends Node2D:"
                                    "\n    uses Kit.Bonus\n"),
                       ("face.gdshader", SPATIAL), ("triangle.tres", TRIANGLE),
                       ("paint_base.gd", PAINT), ("paint.gd", 'extends "paint_base.gd"\n'),
                       ("palette.tres", PALETTE), ("holder.tscn", HOLDER),
                       ("pilot.gd", "extends Node3D\n"), ("prefab.tscn", PREFAB), ("level.tscn", LEVEL),
                       ("parts.gd", INNER), ("part.gd", 'extends "parts.gd".Part\n'), ("part.tscn", PART),
                       ("assembly.tscn", LEVEL.replace("prefab.tscn", "part.tscn") + "charges = 52\n"),
                       ("tex.tres", '[gd_resource type="GradientTexture1D" format=3]\n\n[resource]\n'),
                       ("font.tres", '[gd_resource type="LabelSettings" format=3]\n[resource]\nfont_size = 21\n')):
        (source / name).write_bytes(text.encode())
    client = start_client(cfg, source, data, "source-edits")

    def call(tool, **args):
        return addons_call(client, tool, args)

    def value(scene, node, prop):
        return call("node_get_property", scene=scene, node=node, property=prop)["value"]

    def state(*target):
        return (protocol_snapshot(root), call("transaction_list"),
                call("editor_history", scene=target[0]), value(*target))

    def replacement(path, text):
        return dict(path=path, source=text, expected_sha256=hashlib.sha256((root / path[6:]).read_bytes()).hexdigest())

    def refuse(tool, path, text, *target):
        before = state(*target)
        addons_call(client, tool, replacement(path, text), error="unsaved", mentions=target[0])
        addons_require(state(*target) == before, f"source edits: refused {tool} changed {target[0]}")

    def replace(tool, path, text):
        addons_require(call(tool, **replacement(path, text))["transaction"]
                       and (root / path[6:]).read_bytes() == text.encode(), f"source edits: {path} was not replaced")

    def check_palette():
        scene, palette, other = "res://holder.tscn", "res://palette.tres", "res://font.tres"
        path = "res://paint_base.gd"
        call("scene_open", path=scene)

        def mode():
            props = call("property_list", resource=palette, sub_resource="Stripe")["properties"]
            return next(p["value"] for p in props if p["name"] == "interpolation_mode")

        # A freshly loaded gradient may have the editor's edited flag. Only
        # the unrelated font has a pending action, so the reload must work.
        call("resource_set_property", path=other, property="font_size", value=25, save=False)
        replace("script_write", path, PAINT + "# first\n")
        call("editor_undo", scene=scene, resource=other, save=False)
        addons_require(mode() == 1 and not call("editor_history", scene=scene)["global"]["unsaved"],
                       "lost clean gradient or font save point")
        call("resource_set_property", path=palette, sub_resource="Stripe", property="interpolation_mode",
             value=2, save=False)
        addons_call(client, "script_write", replacement(path, PAINT), error="unsaved", mentions=palette)
        addons_require(mode() == 2, "lost pending gradient edit")
        call("scene_save", path=scene)
        call("resource_set_property", path=other, property="font_size", value=25)
        history = call("editor_history", scene=scene)["global"]
        replace("script_write", path, PAINT)
        addons_require(mode() == 2 and b"interpolation_mode = 2" in (root / "palette.tres").read_bytes()
                       and call("editor_history", scene=scene)["global"] == history, "lost gradient or resource undo")
        call("editor_undo", scene=scene, resource=other)
        addons_require(b"font_size = 21" in (root / "font.tres").read_bytes(), "font undo failed")

        # The saved file omits both defaults. Discard must restore them on
        # the cached objects too, or the next unrelated save writes them back.
        call("resource_set_property", path=palette, sub_resource="Stripe", property="interpolation_mode", value=0)
        saved = (root / "palette.tres").read_bytes()
        addons_require(b"interpolation_mode =" not in saved and b"amount =" not in saved, "defaults present in fixture")
        tx = call("script_write", **replacement(path, PAINT + "# second\n"))["transaction"]["id"]
        call("resource_set_property", path=palette, property="amount", value=67, save=False)
        call("resource_set_property", path=palette, sub_resource="Stripe", property="interpolation_mode",
             value=2, save=False)

        def amount():
            props = call("property_list", resource=palette)["properties"]
            return next(p["value"] for p in props if p["name"] == "amount")

        addons_call(client, "transaction_revert", {"id": tx}, error="unsaved", mentions=palette)
        addons_require((amount(), mode()) == (67, 2), "refusal lost pending palette edits")
        call("transaction_revert", id=tx, discard=True)
        addons_require((amount(), mode()) == (5, 0) and (root / "palette.tres").read_bytes() == saved,
                       "discard kept an edited default")
        call("resource_set_property", path=palette, property="resource_name", value="Palette")
        written = (root / "palette.tres").read_bytes()
        addons_require(b'resource_name = "Palette"' in written and b"interpolation_mode =" not in written
                       and b"amount =" not in written, "the next save restored discarded edits")
        # A discard invalidates the shared Inspector history's save point.
        call("scene_save", path=scene)

    def check_shared_mesh():
        # The second tab retains the mesh while the prefab tab reloads.
        prefab = "res://prefab.tscn"
        call("scene_open", path="res://level.tscn")
        call("scene_open", path=prefab)

        def size():
            props = call("property_list", resource=prefab, sub_resource="Box")["properties"]
            return next(p["value"]["text"] for p in props if p["name"] == "size")

        for saved in (False, True):
            before = (root / "prefab.tscn").read_bytes()
            addons_require(b"size =" not in before and size() == "Vector3(1, 1, 1)", "mesh default missing")
            if not saved:
                change = call("script_write", **replacement("res://pilot.gd", "extends Node3D\n# changed\n"))
            edit = call("resource_set_property", path=prefab, sub_resource="Box", property="size",
                        value=dict(type="Vector3", text="Vector3(2, 2, 2)"), save=saved)
            if saved:
                change = edit
            else:
                addons_call(client, "transaction_revert", {"id": change["transaction"]["id"]}, error="unsaved")
            addons_require(size() == "Vector3(2, 2, 2)", "mesh edit missing")
            call("transaction_revert", id=change["transaction"]["id"], discard=not saved)
            addons_require((root / "prefab.tscn").read_bytes() == before and size() == "Vector3(1, 1, 1)",
                           "shared mesh retained the reverted size")
            call("scene_save", path=prefab)
            addons_require(b"size =" not in (root / "prefab.tscn").read_bytes(), "reverted size was saved again")

    def check_inner_bases():
        # Open the instance first. No other attachment has initialized Part's exports.
        assembly = "res://assembly.tscn"
        call("scene_open", path=assembly)
        addons_require(value(assembly, "Prop", "charges") == 52, "inner base override missing on instance")
        call("scene_save", path=assembly)
        addons_require(b"charges = 52" in (root / "assembly.tscn").read_bytes(), "instance override lost on save")

        scene, script = "res://swap.tscn", "res://swap.gd"
        direct = "extends Node3D\n@export var charges := 3\n"
        call("script_write", path="res://container.gd", source=INNER)
        call("script_write", path=script, source=direct)
        call("scene_build", path=scene, nodes=[dict(name="Part", type="Node3D", script=script)])
        call("node_set_property", scene=scene, node=".", property="charges", value=47)
        changed = call("script_write", **replacement(script, 'extends "container.gd".Part\n'))
        for restore in (False, True):
            if restore:
                replace("script_write", script, direct)
                replace("script_write", "res://container.gd", "extends RefCounted\n")
                reverted = call("transaction_revert", to=changed["transaction"]["id"])
                addons_require(not reverted["stale_scripts"], "restored inner base did not compile")
            addons_require(value(scene, ".", "charges") == 47, "inner base override lost on reload")
            call("scene_save", path=scene)
            addons_require(b"charges = 47" in (root / "swap.tscn").read_bytes(), "inner base override lost on save")

    def check_uniforms():
        shader, material = "res://effect.gdshader", "res://effect.tres"
        text = SHADER.replace("void fragment", "uniform float strength = 1.0;\nuniform sampler2D tex;\nvoid fragment")

        def params():
            props = call("property_list", resource=material)["properties"]
            return {p["name"].split("/")[1]: p.get("value") for p in props if p["name"].startswith("shader_parameter/")}

        def set_uniforms(save_strength=False):
            call("resource_set_property", path=material, property="shader_parameter/strength", value=2.0, save=save_strength)
            call("resource_set_property", path=material, property="shader_parameter/tex", value={"resource": "res://tex.tres"}, save=False)

        tx = call("shader_write", **replacement(shader, text))["transaction"]["id"]
        set_uniforms()
        addons_call(client, "transaction_revert", {"id": tx}, error="unsaved")
        pending = params()
        addons_require(pending["strength"] == 2.0 and pending["tex"]["path"] == "res://tex.tres", "pending uniforms lost")
        call("transaction_revert", id=tx, discard=True)
        # Bring the uniforms back. A stale cached value is invisible while its uniform is absent.
        replace("shader_write", shader, text)
        addons_require(params() == {"strength": None, "tex": None}, "discarded shader overrides returned")
        # The replacement shader hides pending uniforms from the Inspector.
        other = "res://blank.gdshader"
        call("shader_write", path=other, source=SHADER)
        swap = call("shader_write", **replacement(other, SHADER + "// edit\n"))["transaction"]["id"]
        set_uniforms()
        call("resource_set_property", path=material, property="shader", value={"resource": other}, save=False)
        addons_require(not params(), "replacement shader still lists the original uniforms")
        call("transaction_revert", id=swap, discard=True)
        addons_require(params() == {"strength": None, "tex": None}, "discarded uniforms survived a shader swap")
        # A single revert can restore the material file as well as the shader.
        replace("shader_write", shader, SHADER)
        tx = call("shader_write", **replacement(shader, text))["transaction"]["id"]
        set_uniforms(save_strength=True)
        call("transaction_revert", id=tx, cascade=True, discard=True)
        replace("shader_write", shader, text)
        addons_require(params() == {"strength": None, "tex": None}, "reverted material retained overrides")
        call("resource_set_property", path=material, property="resource_name", value="Paint")
        saved = (root / "effect.tres").read_bytes()
        addons_require(b"strength = 2" not in saved and b"tex.tres" not in saved, "discarded uniforms were saved again")
        replace("shader_write", shader, SHADER)
        call("scene_save", path=MAIN)

    def check_override():
        # Resetting a cached mesh briefly removes its surfaces. The instance
        # must only observe the final mesh, or it drops the unsaved override.
        scene, coat = "res://face.tscn", "res://coat.tres"
        call("resource_create", **{"path": coat, "class": "StandardMaterial3D"})
        call("scene_build", path=scene, nodes=[dict(name="Face", type="MeshInstance3D")])
        prop = "surface_material_override/0"
        for key, resource in (("mesh", "res://triangle.tres"), (prop, coat)):
            call("node_set_property", scene=scene, node=".", property=key, value={"resource": resource}, save=False)
        before = state(scene, ".", prop)
        replace("shader_write", "res://face.gdshader", SPATIAL.replace("0.3", "0.7"))
        addons_require(before[-1]["path"] == coat and state(scene, ".", prop)[2:] == before[2:],
                       "shader reload lost the pending surface material")
        call("scene_save", path=scene)
        addons_require(coat.encode() in (root / "face.tscn").read_bytes(), "material override was not saved")

    def restore_export(path, removed, prop, expected, *, resource=None, rewrite=False):
        owner = root / (resource or LIVE)[6:]
        address = dict(resource=resource) if resource else dict(scene=LIVE, node=".")

        def exported():
            props = call("property_list", limit=1000, **address)["properties"]
            return next((p.get("value") for p in props if p["name"] == prop), None)

        saved = owner.read_bytes()
        original = (root / path[6:]).read_bytes().decode()
        addons_require(exported() == expected, f"missing saved {prop} before edit")
        change = call("script_write", **replacement(path, removed))
        addons_require(exported() is None and owner.read_bytes() == saved, f"failed to remove {prop} in memory")
        if rewrite:
            restored = call("script_write", **replacement(path, original))
        else:
            restored = call("transaction_revert", id=change["transaction"]["id"])
        addons_require(not restored["stale_scripts"] and exported() == expected, f"lost saved {prop} after restore")
        call("scene_save", path=LIVE)
        addons_require(owner.read_bytes() == saved, f"second save changed {prop} on disk")

    def resource_refusal(owner, script, sub=None):
        address = dict(resource=owner, limit=1000)
        if sub:
            address["sub_resource"] = sub

        def current():
            props = call("property_list", **address)["properties"]
            return next((p["value"] for p in props if p["name"] == "amount"), None)

        before = state(LIVE, ".", "visible")
        addons_require(current() == 47, "pending resource value missing")
        addons_call(client, "script_write", replacement(script, "extends Resource\n"), error="unsaved", mentions=owner)
        addons_require(current() == 47 and state(LIVE, ".", "visible") == before, "pending resource changed")

    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        check_palette()
        check_shared_mesh()
        check_inner_bases()
        check_override()
        nested = "res://nested.tscn"
        call("scene_build", path=nested, nodes=[dict(name="Runner", type="Node2D"), dict(name="Child", type="Node2D")])
        call("node_attach_script", scene=nested, nodes=["."], script="res://runner.gd", save=False)
        call("node_set_property", scene=nested, node=".", property="charges", value=47, save=False)
        updated = KIT + "    @export var reserve := 17\n"
        refuse("script_write", "res://kit.gd", updated, nested, ".", "charges")
        call("scene_save", path=nested)
        call("node_attach_script", scene=nested, nodes=["Child"], script="res://widget.gd")
        addons_require(value(nested, "Child", "charges") == 3, "inner base export missing on first attachment")
        call("scene_open", path="res://inline.tscn")
        replace("script_write", "res://kit.gd", updated)
        for scene, node, charges in ((nested, ".", 47), (nested, "Child", 3), ("res://inline.tscn", ".", 19)):
            addons_require(value(scene, node, "charges") == charges and value(scene, node, "reserve") == 17,
                           f"nested trait consumer did not refresh in {scene} on {node}")
        call("node_set_property", scene=MAIN, node="Label", property="material", value={"resource": "res://effect.tres"})
        check_uniforms()
        script = (root / "main.gd").read_bytes().decode()
        edits = (("script_write", "res://main.gd", script, script.replace("120.0", "90.0")),
                 ("shader_write", "res://effect.gdshader", SHADER, SHADER.replace("1.0", "0.5")))
        label = (MAIN, "Label", "visible")
        call("node_set_property", scene=MAIN, node="Label", property="visible", value=False, save=False)
        for tool, path, old, new in edits:
            refuse(tool, path, new, *label)
            before = state(*label)
            addons_require(call(tool, **replacement(path, old))["transaction"] is None and state(*label) == before,
                           f"source edits: identical {tool} was not a no-op")
            # Neither creating nor replacing a file the scene does not use may touch its edit.
            other = path.replace("res://", "res://other_")
            call(tool, path=other, source=old)
            replace(tool, other, new)
            addons_require(state(*label)[2:] == before[2:], f"source edits: unrelated {tool} changed the scene")
        before = state(*label)
        call("editor_undo", scene=MAIN, save=False)
        addons_require(value(*label) is True, "source edits: undo lost after refusal")
        call("editor_redo", scene=MAIN, save=False)
        addons_require(state(*label) == before, "source edits: redo differs after refusal")
        call("scene_save", path=MAIN)
        for tool, path, _, new in edits:
            replace(tool, path, new)
            addons_require(value(*label) is False, f"source edits: {tool} retry lost the saved edit")

        # The saved scene does not name live.gd, so only the open scene shows that it is in use.
        call("scene_build", path=LIVE, nodes=[dict(name="Root", type="Node2D")])
        call("node_attach_script", scene=LIVE, nodes=["."], script="res://live.gd", save=False)
        call("node_set_property", scene=LIVE, node=".", property="amount", value=9, save=False)
        addons_require(b"live.gd" not in (root / LIVE[6:]).read_bytes(), "source edits: attachment reached disk")
        removed = "extends Node2D\n"
        refuse("script_write", "res://live.gd", removed, LIVE, ".", "amount")
        call("editor_undo", scene=LIVE, save=False)
        addons_require(value(LIVE, ".", "amount") == 5, "source edits: live undo lost after refusal")
        call("scene_save", path=LIVE)
        replace("script_write", "res://live.gd", removed)

        # A base and a trait can both supply exports without appearing in the scene file.
        base, trait = "res://base.gd", "res://trait.gd"
        call("script_write", path=base, source=SCRIPT + "@export var payload: Resource\n")
        call("script_write", path=trait, source="trait_name PilotTrait\nextends Node2D\n@export var charge := 4\n")
        replace("script_write", "res://live.gd", 'extends "base.gd"\nuses PilotTrait\n')
        call("node_set_property", scene=LIVE, node=".", property="amount", value=47, save=False)
        call("node_set_property", scene=LIVE, node=".", property="charge", value=6, save=False)
        refuse("script_write", base, removed, LIVE, ".", "amount")
        refuse("script_write", trait, "trait_name PilotTrait\nextends Node2D\n", LIVE, ".", "charge")
        call("scene_save", path=LIVE)
        restore_export(base, removed, "amount", 47)
        restore_export(trait, "trait_name PilotTrait\nextends Node2D\n", "charge", 6, rewrite=True)

        # The first resource exists only in the editor. The second has its own file and global history.
        custom = "res://cargo.gd"
        call("script_write", path=custom, source="class_name CargoData\nextends Resource\n@export var amount := 3\n")
        call("node_set_property", scene=LIVE, node=".", property="payload",
             value={"new": "CargoData", "properties": {"amount": 47}}, save=False)
        sub = value(LIVE, ".", "payload")["path"].split("::")[1]
        resource_refusal(LIVE, custom, sub)
        call("scene_close", path=LIVE, discard=True)
        call("scene_open", path=LIVE)
        cargo = "res://cargo.tres"
        call("resource_create", **{"path": cargo, "class": "CargoData"})
        call("resource_set_property", path=cargo, property="amount", value=47, save=False)
        resource_refusal(cargo, custom)
        call("scene_save", path=LIVE)
        restore_export(custom, "class_name CargoData\nextends Resource\n", "amount", 47, resource=cargo)

        # Discarding the creation of a live-only script must remove its attachment as well.
        transient = "res://transient.gd"
        tx = call("script_write", path=transient, source=SCRIPT)["transaction"]["id"]
        call("node_add", scene=LIVE, name="Pending", type="Node2D")
        call("node_attach_script", scene=LIVE, nodes=["Pending"], script=transient, save=False)
        call("node_set_property", scene=LIVE, node="Pending", property="amount", value=47, save=False)
        call("node_set_property", scene=MAIN, node="Label", property="visible", value=True, save=False)
        pending = (LIVE, "Pending", "amount")
        before, other = state(*pending), state(*label)[2:]
        addons_call(client, "transaction_revert", {"id": tx}, error="unsaved", mentions=LIVE)
        addons_require(state(*pending) == before, "refused revert changed pending attachment")
        call("transaction_revert", id=tx, discard=True)
        history = call("editor_history", scene=LIVE)
        addons_require(value(LIVE, "Pending", "script") is None and not history["actions"] and not history["unsaved"]
                       and not (root / "transient.gd").exists() and state(*label)[2:] == other,
                       "discard did not isolate the pending attachment")
    finally:
        code = client.close()
    addons_require(code == 0, "source edits client shutdown failed")
    problems = parity_sandbox_diagnostics(data, client.stderr, 1)
    addons_require(not problems, "source edits diagnostics: " + str(problems))


def check_script_inheritance(cfg: rah_build.Config, tmp: Path) -> None:
    """Both a restore and a forward edit must update the compiled member tables in the editor."""
    source, data = fresh_fixture(tmp, "inheritance"), tmp / "inheritance-data"
    client = start_client(cfg, source, data, "inheritance")

    def call(tool, **args):
        return addons_call(client, tool, args)

    def write(path, text, previous=None):
        return call("script_write", path=path, source=text, **({"expected_sha256": previous} if previous else {}))["sha256"]

    def attach_and_run(scene, script, expected):
        addons_require(call("script_validate", path=script)["scripts"][0]["valid"], "inheritance validation failed")
        call("node_attach_script", scene=scene, nodes=["Copy"], script=script)
        run = call("game_run", scene=scene, duration=0.5, probes=[dict(path=key, at=[0.25]) for key in expected])
        addons_require(run["exit_code"] == 0 and not run["errors"] and run["probes"][0]["values"] == expected,
                       "wrong inherited values in " + scene)

    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        # The restored child sorts before both inputs and regains its base and trait together.
        scene, base, child = "res://restore.tscn", "res://z_base.gd", "res://a_child.gd"
        trait = "res://z_trait.gd"
        original = "extends Node2D\nvar hull := 7\n"
        first = write(base, original)
        trait_text = "trait_name HullBonus\nextends Node2D\n"
        bonus = write(trait, trait_text + "var bonus := 4\n")
        # Trait fields are initialized after the consumer's field initializers.
        second = write(child, """extends "z_base.gd"
uses HullBonus
var seen := 0
func _ready() -> void:
    seen = hull + bonus
""")
        built = call("scene_build", path=scene, nodes=[dict(name="Actor", type="Node2D", script=child),
                                                      dict(name="Copy", type="Node2D")])
        call("scene_open", path=scene)
        saved = protocol_snapshot(root)
        write(child, "extends Node2D\nvar seen := 1\n", second)
        write(base, "extends Node2D\n", first)
        write(trait, trait_text, bonus)
        restored = call("transaction_revert", to=built["transaction"]["id"])
        addons_require(restored["reverted"] == 3 and restored["invariants"]["valid"]
                       and not restored["stale_scripts"] and protocol_snapshot(root) == saved,
                       "script restore did not recover the saved project")
        attach_and_run(scene, child, {".:seen": 11, "Copy:seen": 11})

        # The middle script is unchanged. A new leaf must see the new base member
        # and the middle script's own member at its new offset.
        scene, middle, leaf = "res://forward.tscn", "res://middle.gd", "res://leaf.gd"
        write(middle, 'extends "z_base.gd"\nvar offset_value := 3\n')
        call("scene_build", path=scene, nodes=[dict(name="Actor", type="Node2D", script=middle),
                                               dict(name="Copy", type="Node2D")])
        call("scene_open", path=scene)
        write(base, original + "var boost := 19\n", first)
        write(leaf, 'extends "middle.gd"\nvar total := boost + offset_value\n')
        attach_and_run(scene, leaf, {"Copy:total": 22, "Copy:hull": 7, ".:offset_value": 3})
    finally:
        code = client.close()
    addons_require(code == 0, "inheritance client shutdown failed")
    problems = parity_sandbox_diagnostics(data, client.stderr, 1)
    addons_require(not problems, "inheritance diagnostics: " + str(problems))
