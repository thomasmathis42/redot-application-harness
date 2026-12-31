"""Probable causes annotate groups without rewriting the replay evidence."""

from copy import deepcopy
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from rah_causes import probable_causes  # noqa: E402
from rah_groups import group_findings  # noqa: E402


def diff(frame, old, new, path="Panel:text"):
    return dict(kind="probe_divergence", frame=frame, path=path, expected=old, actual=new)


def summarize(cases, locations=None):
    groups = group_findings(cases, locations or {})
    original = deepcopy((cases, groups))
    causes = probable_causes(cases, groups)
    assert (cases, groups) == original
    assert probable_causes(cases, groups) == causes
    assert sorted(gid for c in causes for gid in c["groups"]) == sorted(g["id"] for g in groups)
    assert [c["id"] for c in causes] == [f"c{i + 1}" for i in range(len(causes))]
    assert all(c["reason"] and c["groups"] for c in causes)
    return causes


def test_clean_and_unrelated_diagnostics():
    assert summarize([dict(name="clean", findings=[])]) == []
    rows = [dict(kind="runtime_error", message="missing node"),
            dict(diff(4, "10s", "9s"), reason="missing"), diff(5, "9s", "8s"),
            dict(diff(6, "8s", "7s"), op="ne")]
    assert len(summarize([dict(name="bad", findings=rows)])) == 4


def test_recurring_offsets_keep_independent_and_compound_edits_separate():
    edits = [("12s 3/9 70W", "11s 3/9 70W"), ("9s 2/9 35W", "8s 2/9 35W"),
             ("9s 3/9 35W", "9s 2/9 35W"), ("8s 4/9 35W", "7s 3/9 35W"),
             ("5s 2/9 20W", "4s 1/9 20W"), ("5s 2/9 20W", "6s 2/9 20W"),
             ("5s 2/9 20W", "3s 2/9 20W")]
    cases = [dict(name=str(i), findings=[diff(20 - i, a, b)]) for i, (a, b) in enumerate(edits)]
    causes = summarize(cases)
    assert [c["groups"] for c in causes] == [["g1", "g2"], ["g3"], ["g4", "g5"], ["g6"], ["g7"]]
    assert causes[0]["first"] == dict(case="1", **cases[1]["findings"][0])


def test_same_offset_needs_same_caption_path_and_subscript():
    rows = [diff(1, "Red 1", "Red 2"), diff(2, "Blue 2", "Blue 3"),
            diff(3, "Red 3", "Red 4", "Other:text"), dict(diff(4, "Red 4", "Red 5"), where="[1]")]
    assert len(summarize([dict(name="colors", findings=rows)])) == 4


def test_display_repeats_state_in_same_case_with_unique_sites():
    state = diff(3, 24, 16, "Cart:load")
    display = diff(5, "Load 24 kg", "Load 16 kg")
    sites = [dict(script="res://cart.gd", function="load", line=i) for i in (3, 4, 5, 6)]
    cause, = summarize([dict(name="haul", findings=[display, state])],
                       {("haul", 1): sites[:2], ("haul", 0): sites[1:]})
    assert cause["groups"] == ["g1", "g2"] and cause["sites"] == sites[:3]
    assert cause["first"] == dict(case="haul", **state)


def test_display_link_requires_unique_prior_state_and_consistent_cases():
    state = diff(3, 24, 16, "Cart:load")
    display = diff(5, "Load 24 kg", "Load 16 kg")
    for rows in ([dict(state, frame=7), display], [dict(state, actual=17), display],
                 [dict(state, expected=True, actual=False), diff(5, "1", "0")]):
        assert len(summarize([dict(name="haul", findings=rows)])) == 2
    ambiguous = [state, dict(state, path="Other:load", frame=4), display]
    assert len(summarize([dict(name="haul", findings=ambiguous)])) == 3
    assert len(summarize([dict(name="haul", findings=[state, display]),
                          dict(name="other", findings=[display])])) == 2


def test_competing_fields_cannot_bridge_via_one_state_group():
    rows = [diff(2, 8, 7, "Cart:load"), diff(3, 4, 3, "Cart:load"),
            diff(4, "8s 4/9", "7s 4/9"), diff(5, "8s 4/9", "8s 3/9")]
    assert len(summarize([dict(name="haul", findings=rows)])) == 3


def test_clock_echo_needs_seconds_and_same_frame_at_actual_physics_rate():
    tick = diff(25, 150, 114, "World:ticks")
    label = diff(25, "Left 4 s", "Left 3 s")
    for source in (tick, diff(25, 3.75, 2.85, "Clock:seconds")):
        rows = [dict(name="wait", physics_fps=40, findings=[source, label])]
        # Separate their onsets so ordinary simultaneous grouping cannot mask a failure.
        rows[0]["findings"].insert(0, dict(source, frame=12))
        assert summarize(rows)[0]["groups"] == ["g1", "g2"]
        for unrelated in (dict(label, frame=26), diff(25, "Left 4 pts", "Left 3 pts")):
            rows[0]["findings"][-1] = unrelated
            assert len(summarize(rows)) == 2


def test_state_changes_need_support_from_the_same_handler():
    cases = [dict(name=str(i), findings=[diff(i, i, i + 1, "Cart:load")]) for i in range(1, 5)]
    handler = dict(action="add", script="res://cart.gd", function="on_add", line=7)
    causes = summarize(cases, {("1", 0): [handler], ("2", 0): [handler],
                               ("3", 0): [dict(handler, action="reset")]})
    assert [c["groups"] for c in causes] == [["g1", "g2"], ["g3"], ["g4"]]
    cases[1]["findings"][0]["actual"] = 12
    assert len(summarize(cases, {("1", 0): [handler], ("2", 0): [handler]})) == 4
