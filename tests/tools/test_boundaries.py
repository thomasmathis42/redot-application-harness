"""Static proximity hints on small projects. No engine and no project code runs."""
import json
from pathlib import Path
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_boundaries  # noqa: E402
import rah_locate  # noqa: E402
from rah_boundaries import boundaries  # noqa: E402

ACTIONS = ["dock", "load", "sound"]


def project(root, **scripts):
    (root / "project.godot").write_text("[application]\n", encoding="utf-8")
    for name, text in scripts.items():
        (root / (name + ".gd")).write_text(text, encoding="utf-8")
    return root


def hints(root, *names, actions=ACTIONS):
    rows = boundaries(root, {f"Node{i}": f"res://{name}.gd" for i, name in enumerate(names)}, actions)
    assert all(row.keys() == {"field", "center", "radius", "action"} for row in rows)
    return [tuple(row.values()) for row in rows]


def scan(root, body, head=""):
    """Return the hints for the body of one function."""
    lines = "".join(f"\t{line}\n" for line in body.split("\n"))
    return hints(project(root, boat=f"extends Node2D\n{head}\nfunc tick():\n{lines}"), "boat")


def test_actions_come_from_the_statement_the_block_or_a_guarded_call(tmp_path):
    root = project(tmp_path, harbor='''extends Node2D
func _physics_process(_delta: float) -> void:
    if Input.is_action_just_pressed("dock") and absi($Boat.berth - 70) <= 5:
        $Boat.moor()
    if Input.is_action_pressed(&'sound'):
        if $Boat.afloat:
            print(absf($Boat.depth - 2.5) < 0.5)
    if Input.is_action_just_pressed("load"):
        fill($Boat)

func fill(boat: Node) -> void:
    if boat.full or absi(boat.berth - 210) > 6:
        return
''', buoy='''extends Node2D
func near(berth: int) -> bool:
    return absi(berth - 30) <= 4
''')
    assert hints(root, "harbor", "buoy") == [("berth", 70, 5, "dock"), ("depth", 2.5, 0.5, "sound"),
                                             ("berth", 210, 6, "load"), ("berth", 30, 4, None)]


@pytest.mark.parametrize("check, expected", [
    ("abs(berth - 70) < 5", ("berth", 70, 5)),
    ("absi(berth-70)>=5", ("berth", 70, 5)),
    ("absf(self.berth - 70.5) > .5", ("berth", 70.5, 0.5)),
    ("5 >= absi($Dock/Boat.berth - 70)", ("berth", 70, 5)),
    ('abs($"Dock/Old Boat".berth - 1_000) <= 5', ("berth", 1000, 5)),
    ('abs(get_node("Dock/Boat").berth - 70) <= 5', ("berth", 70, 5)),
    ("abs(%Boat.position.x - -70) <= 5", ("x", -70, 5)),
    ("abs(70 - berth) <= 5", ("berth", 70, 5)),
    ("abs(berth - BERTH) <= REACH and afloat", ("berth", 70, 5)),
    ("abs(berth - 70) <= 5 && afloat", ("berth", 70, 5)),
    ("not (abs(berth - 70) <= 5)", ("berth", 70, 5)),
    ("(afloat\n\t\tand abs(berth - 70) # near\n\t\t<= 5)", ("berth", 70, 5)),
    ("afloat and \\\n\t\tabs(berth - 70) <= 5", ("berth", 70, 5)),
])
def test_comparison_forms(tmp_path, check, expected):
    head = "const BERTH: int = 70\nconst REACH := 5  # metres\n"
    assert scan(tmp_path, f"if {check}:\n\tpass", head) == [(*expected, None)]


def test_nested_input_and_scalar_limit(tmp_path):
    body = ('if 95 <= $Boat.berth:\n\tif event.is_action_pressed("dock"):\n\t\tpass\n'
            'if abs(depth - 42) <= 3:\n\tif Input.is_action_pressed("load"):\n\t\tpass\n'
            'if depth > 30 * scale:\n\tpass')
    assert scan(tmp_path, body) == [("berth", 95, 0, "dock"), ("depth", 42, 3, "load")]


@pytest.mark.parametrize("line", [
    "# if abs(berth - 70) <= 5:",
    'print("abs(berth - 70) <= 5")',
    'var note = """\nabs(berth - 70) <= 5\n"""',
    "print(abs(berth - 70) == 5)",
    "print(abs(berth - 70) <= 5 * scale)",
    "print(abs(berth - 70) + 1 <= 5)",
    "print(2 * abs(berth - 70) <= 5)",
    "print(9 - 5 >= abs(berth - 70))",
    "print(abs(berth - 70) <= -5)",
    "print(abs(berth - 70) <= reach)",
    "print(abs(berth - target) <= 5)",
    "print(abs(90 - 70) <= 5)",
    "print(abs(berth - 70 - drift) <= 5)",
    "print(abs(berth - 1e999) <= 5)",
    "print(abs(1e999 - 5) <= 5)",
    "print(abs(berth - 70) <= limit(5))",
    "print(tool.abs(berth - 70) <= 5)",
    "print(cabs(berth - 70) <= 5)",
])
def test_unclear_or_hidden_comparisons_are_skipped(tmp_path, line):
    assert scan(tmp_path, line, "var reach = 5\n") == []


def test_constants_are_local_to_their_function(tmp_path):
    root = project(tmp_path, boat='''extends Node2D
func a():
    const REACH = 3
    print(abs(berth - 70) <= REACH)
func b():
    print(abs(berth - 80) <= REACH)
func c():
    const HIDDEN = 9
func d():
    print(abs(berth - 90) <= HIDDEN)
const REACH = 5
''')
    assert hints(root, "boat") == [("berth", 70, 3, None), ("berth", 80, 5, None)]


@pytest.mark.parametrize("body, action", [
    ('if Input.is_action_pressed("dock"):\n\tpass\nprint(CHECK)', None),
    ('if Input.is_action_pressed("dock"):\n\tpass\nelse:\n\tprint(CHECK)', None),
    ('if Input.is_action_pressed("dock"):\n\tpass\nelif Input.is_action_pressed("load"):\n\tprint(CHECK)', "load"),
    ('if Input.is_action_pressed("dock"):\n\tif Input.is_action_pressed("load"):\n\t\tpass\n\tprint(CHECK)', "dock"),
    ('if Input.is_action_pressed("dock"): print(CHECK)', "dock"),
    ('if not Input.is_action_pressed("dock"):\n\tprint(CHECK)', None),
    ('if Input.is_action_just_released("dock"):\n\tprint(CHECK)', None),
    ('if Input.is_action_pressed("secret"):\n\tprint(CHECK)', None),
    ('if Input.is_action_pressed(chosen):\n\tprint(CHECK)', None),
    ('# if Input.is_action_pressed("dock"):\nprint(CHECK)', None),
    ('if Input.is_action_pressed("dock"):\n\tvar note = """\nplain\n"""\n\tprint(CHECK)', "dock"),
])
def test_only_catalog_actions_that_enclose_the_check_are_used(tmp_path, body, action):
    assert scan(tmp_path, body.replace("CHECK", "abs(berth - 70) <= 5")) == [("berth", 70, 5, action)]


def test_calls_link_only_to_functions_of_the_same_script(tmp_path):
    check = "func near():\n\treturn abs(berth - {}) <= 5\n"
    root = project(tmp_path, own='func tick():\n\tif Input.is_action_pressed("dock"):\n\t\tself.near()\n'
                   + check.format(10),
                   other='func tick():\n\tif Input.is_action_pressed("dock"):\n\t\t$Boat.near()\n' + check.format(20),
                   shared='func tick():\n\tif Input.is_action_pressed("dock"):\n\t\tnear()\n'
                   '\tif Input.is_action_pressed("load") and near():\n\t\tpass\n' + check.format(30))
    assert hints(root, "own", "other", "shared") == [
        ("berth", 10, 5, "dock"), ("berth", 20, 5, None), ("berth", 30, 5, "dock"), ("berth", 30, 5, "load")]


def test_only_attached_project_scripts_are_read(tmp_path):
    root = tmp_path / "game"
    root.mkdir()
    check = "func near():\n\treturn abs(berth - 70) <= 5\n"
    project(root, boat="extends Node2D\n", spare=check, crew="class Mate:\n\t" + check.replace("\n\t", "\n\t\t"))
    (root / "notes.txt").write_text(check, encoding="utf-8")
    (tmp_path / "outside.gd").write_text(check, encoding="utf-8")
    paths = ("res://boat.gd", "res://crew.gd", "res://notes.txt", "res://missing.gd", "res://../outside.gd",
             str(tmp_path / "outside.gd"), None, 7)
    assert boundaries(root, {str(i): path for i, path in enumerate(paths)}, ACTIONS) == []
    assert boundaries(root, None, ACTIONS) == []
    assert hints(root, "spare") == [("berth", 70, 5, None)]


def test_results_are_distinct_bounded_and_never_quote_source(tmp_path):
    lines = "".join(f"\tprint(abs(berth - {i}) <= 5, 'private words')\n" * 2 for i in range(100))
    root = project(tmp_path, boat="func tick():\n" + lines)
    before = (root / "boat.gd").read_bytes()
    rows = boundaries(root, {"A": "res://boat.gd", "B": "res://boat.gd"}, ACTIONS)
    assert [row["center"] for row in rows] == list(range(rah_boundaries.MAX_BOUNDARIES))
    assert "private" not in json.dumps(rows) and str(tmp_path) not in json.dumps(rows)
    assert (root / "boat.gd").read_bytes() == before


def test_long_lines_and_unbalanced_source_do_not_hide_later_functions(tmp_path):
    check = "func near():\n\treturn abs(berth - 70) <= 5\n"
    root = project(tmp_path, boat="func a():\n\tprint(" + "1 + " * rah_locate.MAX_LINE + "abs(berth - 9) <= 5)\n"
                   "func b():\n\tprint((\n" + check)
    assert hints(root, "boat") == [("berth", 70, 5, None)]


def test_links_and_unreadable_projects_give_no_hints(tmp_path):
    root = tmp_path / "game"
    root.mkdir()
    project(root, boat="func near():\n\treturn abs(berth - 70) <= 5\n")
    assert hints(root, "boat")
    assert hints(tmp_path / "absent", "boat") == []
    try:
        (root / "linked").symlink_to(tmp_path, target_is_directory=True)
    except OSError:
        pytest.skip("this account cannot create links")
    assert hints(root, "boat") == []
