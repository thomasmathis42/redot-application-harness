"""Deep report source hints use only the bounded local project snapshot."""
from pathlib import Path
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_locate  # noqa: E402
from rah_context import source_context  # noqa: E402


def report(*leads):
    return {"diagnosis": {"causes": [
        {"sites": [{"script": path, "line": line} for path, line in lead]} for lead in leads
    ]}}


def test_guards_dependencies_and_possible_callers(tmp_path):
    (tmp_path / "item.gd").write_text("""func update_count():
    if frozen:
        return
    var step := amount()
    var next := count + step
    var unrelated := other()
    if next <= capacity:
        count = next
        refresh()

func tick():
    update_count()
""", encoding="utf-8")
    (tmp_path / "world.gd").write_text("""func tick():
    # update_count()
    print("item.update_count()")
    item.update_count()
""", encoding="utf-8")
    site = ("res://item.gd", 8)
    rows = source_context(tmp_path, report([site]))[site]
    assert rows == [
        "2: if frozen:", "3: return", "4: var step := amount()", "5: var next := count + step",
        "7: if next <= capacity:", "8: count = next",
        "possible caller res://item.gd:12 update_count()",
        "possible caller res://world.gd:4 item.update_count()",
    ]


def test_writer_and_handler_sites_with_nearby_calls_and_no_other_function(tmp_path):
    (tmp_path / "state.gd").write_text("""func commit():
    apply()
    count += 1
    refresh()
    active = false

func reset():
    count = 0
    active = true
""", encoding="utf-8")
    a, b, c, d = [("res://state.gd", n) for n in (3, 5, 8, 9)]
    data = report([a, b, d])
    data["groups"] = [dict(input_handler=dict(script=c[0], line=c[1]))]
    contexts = source_context(tmp_path, data)
    assert contexts.keys() == {a, b, c, d}
    assert contexts[a] == ["2: apply()", "3: count += 1", "4: refresh()"]
    assert contexts[c] == ["8: count = 0"]


def test_inline_guard_and_alternate_branch(tmp_path):
    (tmp_path / "branch.gd").write_text("""func board():
    if frozen: return
    if near:
        board_now()
    else:
        waiting = true
""")
    site = ("res://branch.gd", 6)
    assert source_context(tmp_path, report([site]))[site] == [
        "2: if frozen: return", "3: if near:", "5: else:", "6: waiting = true"]


def test_guard_can_point_to_one_possible_definition(tmp_path):
    (tmp_path / "actor.gd").write_text("func try_move():\n    if map.allowed(x):\n        moved = true\n")
    helper = "func allowed(x):\n    return x < 4\n"
    (tmp_path / "map.gd").write_text(helper)
    site = ("res://actor.gd", 3)
    assert "possible allowed definition res://map.gd:2 return x < 4" in source_context(tmp_path, report([site]))[site]
    (tmp_path / "other.gd").write_text(helper)
    assert not any("definition" in row for row in source_context(tmp_path, report([site]))[site])


def test_mask_literals_comments_and_multiline_text_before_matching(tmp_path):
    (tmp_path / "view.gd").write_text(r'''func render():
    var label = """secret
    render()
    hidden"""
    text = label + 'private\'value' + "key#value" # confidential
    other = "unfinished
    render()
''', encoding="utf-8")
    site = ("res://view.gd", 5)
    assert source_context(tmp_path, report([site]))[site] == [
        '2: var label = "..."', '5: text = label + "..." + "..."'
    ]


def test_reject_nonproject_paths_and_invalid_lines(tmp_path):
    root = tmp_path / "game"
    root.mkdir()
    outside = tmp_path / "other.gd"
    outside.write_text("var outside = 1", encoding="utf-8")
    (root / "main.gd").write_text("var value = 1", encoding="utf-8")
    (root / "project.godot").write_text("[application]", encoding="utf-8")
    paths = ["res://../other.gd", "../other.gd", str(outside), "res://project.godot", "main.gd", []]
    leads = [[(path, 1)] for path in paths] + [[("res://main.gd", n)] for n in (True, "1", 0, -1, 2)]
    assert source_context(root, report(*leads)) == {}
    assert source_context(root / "absent", report([("res://main.gd", 1)])) == {}


def test_reject_links(tmp_path):
    root = tmp_path / "game"
    root.mkdir()
    (root / "main.gd").write_text("var count = 0", encoding="utf-8")
    data = report([("res://main.gd", 1)])
    assert source_context(root, data)
    link = tmp_path / "link"
    try:
        link.symlink_to(root, target_is_directory=True)
        assert source_context(link, data) == {}
        (root / "alias.gd").symlink_to(root / "main.gd")
    except OSError:
        pytest.skip("this account cannot create links")
    assert source_context(root, data) == {}


def test_snippet_and_file_bounds(tmp_path, monkeypatch):
    (tmp_path / "main.gd").write_text("var total = " + "1" * 500, encoding="utf-8")
    site = ("res://main.gd", 1)
    data = report([site])
    row, = source_context(tmp_path, data)[site]
    assert len(row) <= 125 and row.endswith("...")
    monkeypatch.setattr(rah_locate, "MAX_FILE", 100)
    assert source_context(tmp_path, data) == {}
