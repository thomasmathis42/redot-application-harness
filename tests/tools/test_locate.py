"""Static writer lookup on small projects. No engine and no project code runs."""
import json
from pathlib import Path
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_locate  # noqa: E402
from rah_locate import locate  # noqa: E402

CONFIG = '''[application]
run/main_scene="uid://level"
[autoload]
Bank="*res://bank.gd"
[input]
'''
LEVEL = '''[gd_scene load_steps=3 format=3 uid="uid://level"]
[ext_resource type="Script" path="res://level.gd" id="1"]
[ext_resource type="PackedScene" path="res://boat.tscn" id="2"]
[node name="Level" type="Node2D"]
script = ExtResource("1")
[node name="Boat" parent="." instance=ExtResource("2")]
[node name="Panel" type="Control" parent="."]
[node name="Score" type="Label" parent="Panel"]
'''
BOAT = '''[gd_scene format=3]
[ext_resource type="Script" path="res://boat.gd" id="1"]
[node name="Boat" type="CharacterBody2D"]
script = ExtResource("1")
[node name="Sail" type="Node2D" parent="."]
'''


def project(root, **scripts):
    files = {"project.godot": CONFIG, "level.tscn": LEVEL, "boat.tscn": BOAT,
             **{name + ".gd": text for name, text in scripts.items()}}
    for name, text in files.items():
        (root / name).write_text(text, encoding="utf-8")
    return root


def finding(path, actual=1, **extra):
    return dict({"kind": "expectation_failed", "reason": "mismatch", "path": path, "actual": actual}, **extra)


def sites(root, path, actual=1, scripts=None, **extra):
    cases = [{"name": "plan-0", "findings": [finding(path, actual, **extra)]}]
    return locate(root, cases, scripts or {}).get(("plan-0", 0), [])


def places(rows):
    return [(row["script"], row["function"], row["line"]) for row in rows]


def test_related_velocity_is_not_the_sampled_position(tmp_path):
    root = project(tmp_path, boat="extends CharacterBody2D\nfunc stop():\n    velocity.x = 0\n")
    site, = sites(root, "Boat:position:x", actual=0)
    assert "through velocity" in site["reason"] and "assigns the sampled value" not in site["reason"]


def test_scene_files_replace_missing_discovery(tmp_path):
    root = project(tmp_path, boat='extends CharacterBody2D\nvar cargo := ""\n\nfunc load_up(item):\n\tcargo = item\n',
                   level='extends Node2D\nfunc drop():\n\t$Boat.cargo = ""\n\t$Panel.cargo = ""\n')
    expected = [("res://boat.gd", "load_up", 5), ("res://level.gd", "drop", 3)]
    for path in ("Boat:cargo", "./Boat:cargo", "/root/Level/Boat:cargo"):
        rows = sites(root, path, "tea")
        assert places(rows) == expected
        assert all(row["reason"] == rah_locate.DIRECT for row in rows)
    assert places(sites(root, "Boat:cargo", "tea", {"Boat": "res://boat.gd"})) == expected


def test_result_keys_and_ineligible_findings(tmp_path):
    root = project(tmp_path, boat="extends Node2D\nvar cargo = 0\nfunc fill():\n\tcargo += 1\n")
    cases = [{"name": "a", "findings": [{"kind": "runtime_error", "message": "x"}, finding("Boat:cargo"),
                                        finding("Boat:cargo", reason="missing"), finding("Boat:unknown")]},
             {"name": "b", "findings": [finding("Boat:cargo", kind="probe_divergence")]}]
    located = locate(root, cases, {})
    assert located.keys() == {("a", 1), ("b", 0)}
    assert located["a", 1] == located["b", 0]
    # Nothing to locate means the project is never opened.
    assert locate(tmp_path / "absent", [{"name": "a", "findings": []}], {}) == {}


def test_input_handler_uses_prior_press_and_skips_ambiguous_matches(tmp_path):
    from rah_groups import group_findings

    code = '''extends Node
func _input(event):
    if event.is_action_pressed(&"launch"):
        pass
    if event.is_action_pressed("pause"):
        pass
'''
    root = project(tmp_path, level=code)
    plan = dict(expect=[dict(at=1)], timeline=[dict(t=0.5, action="launch"),
                                               dict(t=0.7, action="launch", pressed=False),
                                               dict(t=1.5, action="pause")])
    cases = [dict(name="trial", replay=plan, findings=[finding("Boat:cargo", index=0, frame=60)])]
    group, = group_findings(cases, locate(root, cases, {}))
    assert group["input_handler"] == dict(script="res://level.gd", function="_input", line=3, action="launch")
    assert not group["sites"]
    cases[0]["physics_fps"] = 60
    plan["timeline"][-1]["t"] = 0.999  # Rounds to the sample tick, after observation.
    assert locate(root, cases, {})["trial", 0] == [group["input_handler"]]
    project(root, level=code, boat=code)
    assert not locate(root, cases, {})


def test_ui_writers_through_references_aliases_and_calls(tmp_path):
    root = project(tmp_path, level='''extends Node2D
@onready var label: Label = $Panel/Score
var other
func _ready():
	other = get_node("Panel/Score")
func a():
	label.text = "a = %d" % 1
func b():
	other.set_text("b")
func c(label):
	label.text = "someone else"
''')
    assert places(sites(root, "Panel/Score:text", "x")) == [("res://level.gd", "a", 7), ("res://level.gd", "b", 9),
                                                            ("res://level.gd", "c", 11)]
    rows = sites(root, "Panel/Score:text", "x")
    assert [row["reason"] for row in rows] == [rah_locate.DIRECT] * 2 + [rah_locate.UNRESOLVED]


def test_visibility_calls_tweens_and_literal_lists(tmp_path):
    root = project(tmp_path, level='''extends Node2D
func a():
	for part in [$Panel, $Boat]:
		part.hide()
func b():
	$Panel.show()
func c(tween):
	tween.tween_property($Panel, "modulate:a", 0.0, 1.0)
''')
    rows = sites(root, "Panel:visible", True)
    assert places(rows) == [("res://level.gd", "b", 6), ("res://level.gd", "a", 4)]
    assert "assigns the sampled value" in rows[0]["reason"] and "assigns" not in rows[1]["reason"]
    assert places(sites(root, "Panel:modulate:a")) == [("res://level.gd", "c", 8)]
    assert sites(root, "Panel:modulate:r") == []


def test_nested_components_keep_axes_apart_and_include_motion(tmp_path):
    root = project(tmp_path, boat='''extends CharacterBody2D
func a():
	position.x = 1
func b():
	position.y = 2
func c():
	velocity = Vector2.ONE
func d():
	$Sail.position.x = 3
''')
    assert places(sites(root, "Boat:position:x")) == [("res://boat.gd", "a", 3), ("res://boat.gd", "c", 7)]
    assert places(sites(root, "Boat:position:y")) == [("res://boat.gd", "b", 5), ("res://boat.gd", "c", 7)]
    assert places(sites(root, "Boat/Sail:position:x")) == [("res://boat.gd", "d", 9)]
    rows = sites(root, "Boat:position", kind="combined_motion")
    assert places(rows)[0] == ("res://boat.gd", "c", 7) and "through velocity" in rows[0]["reason"]


def test_nested_object_class_and_base_script(tmp_path):
    root = project(tmp_path, boat='extends "res://vessel.gd"\n',
                   vessel="class_name Vessel\nextends Node2D\nvar hull := Hull.new()\nfunc fix():\n\thull.wear = 0\n",
                   hull="class_name Hull\nvar wear = 0\nfunc hit(wear):\n\tself.wear += wear\n\twear = 9\n")
    rows = sites(root, "Boat:hull:wear", 5)
    assert places(rows) == [("res://vessel.gd", "fix", 5), ("res://hull.gd", "hit", 4)]
    assert rows[1]["reason"] == rah_locate.NESTED


def test_text_that_only_looks_like_a_write(tmp_path):
    root = project(tmp_path, boat='''extends Node2D
var cargo = 0: # cargo = 1
	set(value):
		cargo = value
var note = """
func fake():
	cargo = 2
"""
class Inner:
	var cargo
	func f():
		cargo = 3
func a(cargo = Vector2(1, 2),
		b = 4):
	cargo = 5
func b():
	var cargo = 6
	cargo = 7
func c():
	print("x: cargo = 8", cargo == 9)
	var table = {
		cargo = 10,
	}
	timer.connect(func():
		cargo = 11
	)
''')
    assert places(sites(root, "Boat:cargo", 0)) == [("res://boat.gd", "cargo.set", 4), ("res://boat.gd", "c", 25)]


def test_autoload_short_form_and_sampled_value_order(tmp_path):
    root = project(tmp_path, bank='extends Node\nvar state = ""\nfunc a():\n\tstate = "open"\nfunc b():\n\tstate = "shut"  # done\n',
                   level='extends Node2D\nfunc c():\n\tBank.state = "lost"\n')
    for path in ("Bank.state", "/root/Bank:state"):
        rows = sites(root, path, "shut")
        assert places(rows) == [("res://bank.gd", "b", 6), ("res://bank.gd", "a", 4), ("res://level.gd", "c", 3)]
        assert [("sampled" in row["reason"]) for row in rows] == [True, False, False]


def test_uncertain_receivers_and_spawned_nodes_are_marked_ambiguous(tmp_path):
    root = project(tmp_path, gull="extends Node2D\nvar hp = 3\nfunc rest():\n\thp = 3\n",
                   level="extends Node2D\nfunc hit(body):\n\tbody.hp -= 1\n\tbody.position = Vector2.ZERO\n")
    rows = sites(root, "Flock/Gull2:hp")
    assert places(rows) == [("res://gull.gd", "rest", 4), ("res://level.gd", "hit", 3)]
    assert all(row["reason"].startswith("ambiguous") for row in rows)
    # An engine property on an unknown receiver says nothing about this node.
    assert sites(root, "Flock/Gull2:position:x") == []


def test_declaration_is_reported_when_nothing_writes(tmp_path):
    root = project(tmp_path, boat="extends Node2D\n@export var cargo = 4\n")
    row, = sites(root, "Boat:cargo", 4)
    assert row == dict(script="res://boat.gd", function=None, line=2, reason=rah_locate.INITIAL)


def test_results_are_short_and_never_quote_source(tmp_path):
    root = project(tmp_path, boat='extends Node2D\nvar cargo = ""\nfunc a():\n' + '\tcargo = "private words"\n' * 9)
    rows = sites(root, "Boat:cargo", "private words")
    assert len(rows) == rah_locate.MAX_SITES
    assert all(row.keys() == {"script", "function", "line", "reason"} for row in rows)
    assert "private" not in json.dumps(rows) and str(tmp_path) not in json.dumps(rows)


def test_untrusted_paths_never_open_files(tmp_path):
    root = tmp_path / "game"
    root.mkdir()
    project(root, level="extends Node2D\n")
    (tmp_path / "outside.gd").write_text("var cargo = 0\nfunc a():\n\tcargo = 1\n", encoding="utf-8")
    for path in ("res://../outside.gd", str(tmp_path / "outside.gd"), "res://missing.gd", 7):
        assert sites(root, "Boat:cargo", scripts={"Boat": path}) == []


def test_limits_mark_partial_results_and_skip_large_files(tmp_path, monkeypatch):
    writer = "extends Node2D\nvar cargo = 0\nfunc a():\n\tcargo = 1\n"
    root = project(tmp_path, boat=writer, level="extends Node2D\n#" + "x" * 4000)
    monkeypatch.setattr(rah_locate, "MAX_FILE", 2000)
    row, = sites(root, "Boat:cargo", 5)
    assert row["reason"].endswith("search limit reached")
    monkeypatch.setattr(rah_locate, "MAX_ENTRIES", 1)
    assert sites(root, "Boat:cargo", 5) == []


def test_links_and_unreadable_projects_give_no_sites(tmp_path):
    root = tmp_path / "game"
    root.mkdir()
    project(root, boat="extends Node2D\nvar cargo = 0\nfunc a():\n\tcargo = 1\n")
    assert sites(root, "Boat:cargo")
    assert sites(tmp_path / "absent", "Boat:cargo") == []
    try:
        (root / "linked").symlink_to(tmp_path, target_is_directory=True)
    except OSError:
        pytest.skip("this account cannot create links")
    assert sites(root, "Boat:cargo") == []
