"""Check adaptive schedules in physics ticks on an unrelated one-axis example."""

import math
from pathlib import Path
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from rah_check import adaptive_seeds, followups  # noqa: E402
from rah_coverage import _route, expand, observations  # noqa: E402
from rah_inputs import input_gaps  # noqa: E402
from rah_scenarios import generate  # noqa: E402

PATH = "Ship:depth"
CATALOG = {"actions": ["down", "up", "turn", "dock", "retry"], "paths": [PATH],
           "scripts": {"Ship": "res://ship.gd"}}
SOURCE = """extends Node
func drive():
    if abs(depth - 41) <= 6:
        collect()
    if Input.is_action_pressed("turn") and abs(depth - 86) < 9:
        rotate_arm()
    if Input.is_action_just_pressed("dock") and abs(depth - 140) <= 12:
        finish()
    if depth >= 155:
        stop()
"""


def simulate(case, hz=37, wall=500):
    plan = case["plan"]
    held, actions, probes = set(), [], []
    depth = 5
    times = {round(t * hz) for t in plan["probes"][0]["at"]}
    for tick in range(math.ceil(plan["duration"] * hz) + 1):
        if tick in times:
            probes.append(dict(frame=tick, values={PATH: depth}))
        for event in plan["timeline"]:
            if round(event["t"] * hz) == tick:
                a = event["action"]
                (held.add if event["pressed"] else held.remove)(a)
        actions.extend((a, depth) for a in held if a not in ("down", "up"))
        depth = min(wall, max(5, depth + 3 * (("down" in held) - ("up" in held))))
    assert not held
    return actions, dict(ok=True, physics_fps=hz, probes=probes)


def replay(case, hz=37, repeat=False, loose=False):
    """Sample a toggled side that decides whether the goal counts.

    repeat toggles on every held tick. loose accepts the goal on the wrong side.
    """
    plan, held, rows = case["plan"], set(), []
    depth, side, score = 5, 0, 0
    times = {round(t * hz) for t in plan["probes"][0]["at"]}
    for tick in range(math.ceil(plan["duration"] * hz) + 1):
        if tick in times:
            rows.append((tick, side, score))
        fresh = set()
        for event in plan["timeline"]:
            if round(event["t"] * hz) == tick:
                (held.add if event["pressed"] else held.remove)(event["action"])
                if event["pressed"]:
                    fresh.add(event["action"])
        if "turn" in (held if repeat else fresh) and abs(depth - 86) < 9:
            side = 1 - side
        if "dock" in fresh and abs(depth - 140) <= 12 and (loose or side == 0):
            score += 1
        depth = max(5, depth + 3 * (("down" in held) - ("up" in held)))
    return rows


def named(cases, prefix):
    return [case for case in cases if case["name"].startswith(prefix)]


def setup(project, hz=37, source=SOURCE):
    (project / "ship.gd").write_text(source, encoding="utf8")
    cases = generate(CATALOG["actions"], CATALOG["paths"])
    seeds = adaptive_seeds(cases)
    runs = [simulate(case, hz)[1] for case in seeds]
    return cases, seeds, runs


@pytest.mark.parametrize("hz", [37, 60, 120])
def test_independent_approaches_and_changed_state(tmp_path, hz):
    _, seeds, runs = setup(tmp_path, hz)
    main, spare, axis = expand(tmp_path, CATALOG, seeds, runs)
    assert axis["path"] == PATH
    direct, switched, cycle = [simulate(c, hz)[0] for c in main[:3]]
    assert direct == [("dock", 128)]
    assert switched == [("turn", 86), ("dock", 140)]
    assert cycle == [("dock", 140), ("turn", 86), ("dock", 140), ("retry", 140)]
    assert [simulate(c, hz)[0] for c in named(main, "hold-")] == [[("turn", 86), ("turn", 86)]]
    checks = [simulate(c, hz)[0] for c in named(spare, "range-")]
    assert [("dock", 125)] in checks and [("dock", 131)] in checks and [("turn", 77)] in checks
    assert all(len(row) <= 1 for row in checks)


@pytest.mark.parametrize("hz", [37, 60, 120])
def test_repeated_switch_cannot_mask_a_goal_fault(tmp_path, hz):
    _, seeds, runs = setup(tmp_path, hz)
    main, _, axis = expand(tmp_path, CATALOG, seeds, runs)
    [case] = named(main, "switch:")
    clean = replay(case, hz)
    repeat, loose, both = [replay(case, hz, **faults) for faults in
                           (dict(repeat=True), dict(loose=True), dict(repeat=True, loose=True))]
    assert clean == repeat != loose == both

    # Holding the switch on the way to the goal hides the second fault.
    switch, goal = [next(t for t in axis["targets"] if t["action"] == a) for a in ("turn", "dock")]
    paths = {action: [PATH] for action in CATALOG["actions"]}
    masked = _route(axis, paths, "masked", [(switch["center_tick"], "turn", 2), (goal["center_tick"], "dock", 1)])
    assert replay(masked, hz, repeat=True) == replay(masked, hz, repeat=True, loose=True)


@pytest.mark.parametrize("hz", [37, 60, 120])
def test_isolated_hold_samples_every_activation(tmp_path, hz):
    _, seeds, runs = setup(tmp_path, hz)
    main, _, _ = expand(tmp_path, CATALOG, seeds, runs)
    [case] = named(main, "hold-")
    press = next(round(e["t"] * hz) for e in case["plan"]["timeline"] if e["action"] == "turn")

    def sides(**faults):
        rows = replay(case, hz, **faults)
        return [side for tick, side, _ in rows if press <= tick <= press + 2], rows[-1][1]

    # A sample at the press precedes it. The repeat shows on the next tick and at the end.
    assert sides() == ([0, 1, 1], 1)
    assert sides(repeat=True) == ([0, 1, 0], 0)


def test_isolated_hold_is_scheduled_before_spare_cases(tmp_path):
    cases, seeds, runs = setup(tmp_path)
    main, spare, _ = expand(tmp_path, CATALOG, seeds, runs)
    inputs = input_gaps(seeds, runs)
    assert [c["name"].split(":")[0] for c in main[:3]] == ["approach", "switch", "return"]
    assert inputs and main[4:] == inputs
    follow, _, deferred = followups(cases, seeds, runs, len(seeds) + len(main), main, spare)
    assert follow == main
    assert named(follow, "hold-")[0]["name"] not in deferred


def test_goal_is_held_when_no_switch_precedes_it(tmp_path):
    source = SOURCE.replace('Input.is_action_pressed("turn") and abs(depth - 86) < 9', "charged")
    _, seeds, runs = setup(tmp_path, source=source)
    main, spare, _ = expand(tmp_path, CATALOG, seeds, runs)
    assert simulate(named(main, "hold:")[0])[0] == [("dock", 140), ("dock", 140)]
    assert not named(main, "switch:") and not named(main + spare, "hold-")


def test_each_switch_is_tapped_before_the_goal_and_held_alone(tmp_path):
    source = SOURCE + '''    if Input.is_action_pressed("retune") and abs(depth - 110) <= 6:
        change_band()
'''
    catalog = dict(CATALOG, actions=[*CATALOG["actions"], "retune"])
    (tmp_path / "ship.gd").write_text(source, encoding="utf8")
    seeds = adaptive_seeds(generate(catalog["actions"], catalog["paths"]))
    main, _, _ = expand(tmp_path, catalog, seeds, [simulate(case)[1] for case in seeds])
    assert simulate(named(main, "switch:")[0])[0] == [("turn", 86), ("retune", 110), ("dock", 140)]
    assert [simulate(case)[0] for case in named(main, "hold-")] == [[("turn", 86)] * 2, [("retune", 110)] * 2]


def test_report_requires_a_real_observation_at_the_press(tmp_path):
    _, seeds, runs = setup(tmp_path)
    main, _, axis = expand(tmp_path, CATALOG, seeds, runs)
    def dock(wall):
        results = [simulate(case, wall=wall)[1] for case in main]
        return next(row for row in observations(axis, main, results) if row["action"] == "dock")

    assert dock(500)["nearest_edge_error"] == 0
    assert dock(100)["nearest_edge_error"] == 28
    assert not dock(100)["inside"]
    assert all(row["nearest_edge_error"] is None for row in observations(axis, main, [{"ok": False}] * len(main)))


def test_case_budget_deduplicates_and_reports_untested_routes(tmp_path):
    cases, seeds, runs = setup(tmp_path)
    main, spare, _ = expand(tmp_path, CATALOG, seeds, runs)
    follow, count, deferred = followups(cases, seeds, runs, len(seeds) + 2, main, spare)
    assert follow == main[:2] and count == 2
    assert main[2]["name"] in deferred
    full, _, _ = followups(cases, seeds, runs, 32, main, spare)
    assert len({str(c["plan"]["timeline"]) for c in full}) == len(full)


def test_failed_action_never_becomes_a_passive_goal(tmp_path):
    _, seeds, runs = setup(tmp_path)
    for case, result in zip(seeds, runs):
        if "dock" in case["actions"]:
            result["ok"] = False
    main, spare, axis = expand(tmp_path, CATALOG, seeds, runs)
    assert all(t["center"] != 140 for t in axis["targets"])
    assert all("dock" not in c["actions"] for c in main + spare)
