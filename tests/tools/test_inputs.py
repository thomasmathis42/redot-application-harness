"""Standard input combinations added after the seed runs."""
import copy
import math
from pathlib import Path
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_run as runner  # noqa: E402
from rah_inputs import input_gaps  # noqa: E402
from rah_scenarios import adapt, generate  # noqa: E402

ACTIONS = ["left", "right", "boost", "use", "restart"]
PATHS = ["Body:position:x", "Body:energy", ".:ticks", ".:round"]


def play(plan, fps=60, ticks=1080, start=0, energy=90, spend_blocked=False, prefer_right=False, reset_energy=True):
    """Move a body along a bounded line, recording probes before each frame's input."""
    x, charge, left, turn, down, rows = start, energy, ticks, 1, set(), []
    at = {math.floor(t * fps + 0.5) for probe in plan["probes"] for t in probe["at"]}
    for frame in range(math.ceil(plan["duration"] * fps) + 1):
        if frame in at:
            values = {"Body:position:x": x, "Body:energy": charge, ".:ticks": left, ".:round": turn}
            rows.append({"frame": frame, "t": frame / fps,
                         "values": {probe["path"]: values[probe["path"]] for probe in plan["probes"]}})
        for event in plan["timeline"]:
            if math.floor(event["t"] * fps + 0.5) == frame:
                (down.add if event["pressed"] else down.discard)(event["action"])
                if event["action"] == "restart" and event["pressed"] and left <= 0:
                    x, left, turn = start, ticks, turn + 1
                    charge = energy if reset_energy else charge
        if left <= 0:
            continue
        left -= 1
        way = ("right" in down) - ("left" in down)
        if prefer_right and "right" in down:
            way = 1
        fast = "boost" in down and charge > 0
        target = min(max(x + way * (4 if fast else 2), 0), 1000)
        if fast and (target != x or spend_blocked):
            charge -= 1
        x = target
    return {"ok": True, "physics_fps": fps, "ended_by": "duration", "probes": rows}


def seeds(actions=ACTIONS, paths=PATHS, **world):
    cases = generate(actions, paths)
    return cases, [play(case["plan"], **world) for case in cases]


def names(cases):
    return [case["name"] for case in cases]


def spans(case):
    down, found = {}, {}
    for event in case["plan"]["timeline"]:
        if event["pressed"]:
            down[event["action"]] = event["t"]
        else:
            found[event["action"]] = (down.pop(event["action"]), event["t"])
    assert not down
    return found


def pick(cases, prefix):
    return [case for case in cases if case["name"].startswith(prefix + ":")]


def test_cases_are_ordered_valid_and_deterministic():
    cases, runs = seeds()
    before = copy.deepcopy((cases, runs))
    extra = input_gaps(cases, runs)
    assert names(extra) == ["blocked:left+boost", "cancel:right+left", "expired:right+boost+restart"]
    assert (cases, runs) == before and input_gaps(cases, runs) == extra
    assert not set(names(extra)) & set(names(cases))
    for case in extra:
        assert case.keys() == {"name", "kind", "actions", "plan"} and case["kind"] == "sequence"
        assert set(spans(case)) == set(case["actions"]) <= set(ACTIONS)
        assert [probe["path"] for probe in case["plan"]["probes"]] == PATHS
        samples = case["plan"]["probes"][0]["at"]
        assert samples == sorted(set(samples)) and samples[-1] == case["plan"]["duration"]
        runner.prepare(case["plan"])
    # Existing timelines are not repeated.
    assert input_gaps(cases + extra, runs + [play(case["plan"]) for case in extra]) == []


@pytest.mark.parametrize("prefix,bad", [
    ("blocked", {"spend_blocked": True}), ("cancel", {"prefer_right": True}), ("expired", {"reset_energy": False})])
def test_each_case_observes_its_behaviour(prefix, bad):
    case, = pick(input_gaps(*seeds()), prefix)
    assert play(case["plan"])["probes"] != play(case["plan"], **bad)["probes"]


def test_combined_inputs_start_and_end_with_the_single_cases():
    cases, runs = seeds()
    single = spans(next(case for case in cases if case["name"] == "single:left"))["left"]
    for case in input_gaps(cases, runs)[:2]:
        assert set(spans(case).values()) == {single}
        assert case["plan"]["probes"] == cases[0]["plan"]["probes"]


def test_blocked_needs_a_blocked_direction_and_a_modifier():
    assert pick(input_gaps(*seeds(start=500)), "blocked") == []
    assert pick(input_gaps(*seeds(["left", "right", "use"])), "blocked") == []
    assert pick(input_gaps(*seeds(paths=PATHS[1:])), "blocked") == []
    # Neither vertical direction moves, so nothing shows that they are blocked.
    extra = input_gaps(*seeds(["left", "right", "up", "down", "sprint"]))
    assert names(pick(extra, "blocked")) == ["blocked:left+sprint"]
    assert names(pick(extra, "cancel")) == ["cancel:right+left", "cancel:up+down"]


def test_blocked_cases_are_bounded():
    extra = input_gaps(*seeds(["left", "right", "sprint", "dash", "turbo"]))
    assert names(pick(extra, "blocked")) == ["blocked:left+sprint", "blocked:left+dash"]


@pytest.mark.parametrize("fps,ticks", [(60, 1080), (30, 90), (120, 3600), (60, 1000)])
def test_restart_directly_follows_the_tick_countdown(fps, ticks):
    case, = pick(input_gaps(*seeds(fps=fps, ticks=ticks)), "expired")
    start, end = spans(case)["restart"]
    assert ticks / fps < start <= ticks / fps + 0.31
    assert case["plan"]["duration"] <= 32 and len(case["plan"]["probes"][0]["at"]) <= 11
    rows = {row["t"]: row["values"] for row in play(case["plan"], fps=fps, ticks=ticks)["probes"]}
    before = [values for t, values in rows.items() if t <= start + 1e-6]
    assert before[-1][".:ticks"] == 0 and before[-2][".:ticks"] > 0 and before[-1]["Body:position:x"] > 0
    after = [values for t, values in rows.items() if t > end]
    assert len(after) >= 2 and all(values[".:round"] == 2 for values in after)


@pytest.mark.parametrize("ticks", [60, 1801, 7200])
def test_restart_wait_is_bounded(ticks):
    assert pick(input_gaps(*seeds(ticks=ticks)), "expired") == []


def rewrite(runs, path, value):
    for run in runs:
        for row in run["probes"]:
            row["values"][path] = value(row)


def test_only_tick_countdowns_count():
    paths = [*PATHS, "Other:position:y", ".:value"]
    cases = generate(ACTIONS, paths)
    runs = [play(dict(case["plan"], probes=case["plan"]["probes"][:4])) for case in cases]
    rewrite(runs, "Other:position:y", lambda row: 900 - row["frame"])
    rewrite(runs, ".:value", lambda row: 600.5 - row["frame"])
    rewrite(runs, ".:ticks", lambda row: 1080 - 2 * row["frame"])
    assert pick(input_gaps(cases, runs), "expired") == []
    rewrite(runs, ".:ticks", lambda row: 1080)
    assert pick(input_gaps(cases, runs), "expired") == []
    # An unnamed whole number qualifies, but a named clock is preferred to it.
    rewrite(runs, ".:value", lambda row: 1500 - row["frame"])
    assert 25 < spans(pick(input_gaps(cases, runs), "expired")[0])["restart"][0] < 26
    rewrite(runs, ".:ticks", lambda row: 1080 - row["frame"])
    assert 18 < spans(pick(input_gaps(cases, runs), "expired")[0])["restart"][0] < 19


@pytest.mark.parametrize("seconds,expected", [(18, 0), (25, 0), (5, 1)])
def test_a_clock_in_seconds_is_left_to_adapt(seconds, expected):
    cases = generate(ACTIONS, [*PATHS, ".:time_left"])
    runs = [play(dict(case["plan"], probes=case["plan"]["probes"][:4])) for case in cases]
    rewrite(runs, ".:time_left", lambda row: seconds - row["t"])
    assert any("restart" in case["actions"] for case in adapt(cases, runs, 8))
    assert len(pick(input_gaps(cases, runs), "expired")) == expected


def test_only_successful_actions_are_used():
    cases, runs = seeds()
    failed = {"ok": False, "error": {"code": "timeout", "message": ""}}

    def without(name, bad=failed):
        return input_gaps(cases, [bad if case["name"] == name else run for case, run in zip(cases, runs)])

    for name in ("left", "right", "boost", "restart"):
        index = names(cases).index("single:" + name)
        for bad in (failed, dict(runs[index], ended_by="exited"), dict(runs[index], probes=[])):
            assert all(name not in case["actions"] for case in without("single:" + name, bad))
    assert names(without("single:boost")) == ["cancel:right+left", "expired:right+restart"]
    assert without("idle") == input_gaps(cases, [failed] * len(cases)) == input_gaps([], []) == []
    with pytest.raises(ValueError):
        input_gaps(cases, runs[1:])


def test_dropped_probes_stay_dropped():
    cases, runs = seeds()
    for case in cases:
        if case["name"] == "single:boost":
            case["plan"] = dict(case["plan"], probes=case["plan"]["probes"][:-1])
    kept = {case["name"].split(":")[0]: len(case["plan"]["probes"]) for case in input_gaps(cases, runs)}
    assert kept == {"blocked": 3, "cancel": 4, "expired": 3}
