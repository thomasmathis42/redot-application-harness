"""Synthetic cases for the Beacon Yard pursuit check."""

import copy
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests/benchmarks/beacon_yard"))
from pursuit import check_pursuit

A, B, P = "Sentries/SentryA", "Sentries/SentryB", "Player"
ARGS = (A, B, P, 1.9, 720, 1140)
PLAYER = [0.0, 0.0, 11.0]


def _sample(frame, where, contacts, attacks, health):
    motion = {"status": "ok", "frame": frame, "objects": []}
    physics = {"status": "ok", "frame": frame, "objects": [], "rays": []}
    values = {f"{P}:health": health, f"{P}:position": {"type": "Vector3", "text": "Vector3(0, 0, 11)"}}
    for node in (A, B):
        x, y, z = where[node]
        motion["objects"] += [{"node": node, "status": "ok", "position": [x, y, z]},
                              {"node": f"{node}/Agent", "status": "ok", "navigation_status": "following"}]
        physics["objects"].append({"node": node, "status": "ok", "contact_status": "ok",
                                   "position": [x, y, z], "truncated": False, "contact_count": len(contacts.get(node, [])),
                                   "contacts": [{"collider": c} for c in contacts.get(node, [])]})
        values[f"{node}:position"] = {"type": "Vector3", "text": f"Vector3({x}, {y}, {z})"}
        values[f"{node}:alive"] = True
        values[f"{node}:attacks_landed"] = attacks[node]
    motion["objects"].append({"node": P, "status": "ok", "position": PLAYER})
    return motion, physics, {"frame": frame, "t": frame / 60, "values": values}


def _result(end_where, end_contacts, end_attacks, health=60, mid_contacts=None):
    start = _sample(720, {A: [6.0, 0.0, 4.0], B: [-5.0, 0.0, 5.0]}, {}, {A: 0, B: 0}, 100)
    mid = _sample(900, end_where, mid_contacts or end_contacts, {A: 0, B: 0}, 90)
    end = _sample(1140, end_where, end_contacts, end_attacks, health)
    return {"motion_3d": [s[0] for s in (start, mid, end)],
            "physics_3d": [s[1] for s in (start, mid, end)],
            "probes": [s[2] for s in (start, mid, end)]}


IN_REACH = {A: [1.2, 0.0, 10.0], B: [-1.2, 0.0, 10.0]}


def test_both_reach_and_attack():
    # Touching each other while both are in reach is a legitimate stationary attack.
    touching = {A: ["Nav/Floor/Body", B], B: [A]}
    assert check_pursuit(_result(IN_REACH, touching, {A: 3, B: 4}), *ARGS) == []


def test_arrested_by_teammate_outside_reach():
    where = {A: [2.18, 0.0, 9.28], B: [1.48, 0.0, 9.85]}
    problems = check_pursuit(_result(where, {A: [B]}, {A: 0, B: 5}), *ARGS)
    assert any("arrested outside reach" in p and A in p for p in problems)
    assert any(f"{A} attacks_landed" in p for p in problems)
    assert not any(B in p.split()[0] for p in problems)


def test_short_without_teammate_contact_is_not_arrest():
    where = {A: [4.0, 0.0, 9.0], B: IN_REACH[B]}
    problems = check_pursuit(_result(where, {}, {A: 1, B: 1}), *ARGS)
    assert any("did not reach" in p for p in problems)
    assert not any("arrested" in p for p in problems)


def test_health_and_start_range():
    result = _result(IN_REACH, {}, {A: 1, B: 1}, health=100)
    result["motion_3d"][0]["objects"][0]["position"] = [1.0, 0.0, 10.0]
    result["physics_3d"][0]["objects"][0]["position"] = [1.0, 0.0, 10.0]
    result["probes"][0]["values"][f"{A}:position"]["text"] = "Vector3(1, 0, 10)"
    problems = check_pursuit(result, *ARGS)
    assert any("health did not drop" in p for p in problems)
    assert any("started within reach" in p for p in problems)


def test_missing_evidence_never_passes():
    good = _result(IN_REACH, {}, {A: 1, B: 1})
    assert check_pursuit({}, *ARGS)
    assert check_pursuit(None, *ARGS)
    for mutate in (
        lambda r: r.pop("physics_3d"),
        lambda r: r["motion_3d"].pop(),
        lambda r: r["probes"].pop(0),
        lambda r: r["physics_3d"].pop(),
        lambda r: r["probes"][2]["values"].pop(f"{B}:attacks_landed"),
        lambda r: r["probes"][2]["values"].pop(f"{P}:health"),
        lambda r: r["motion_3d"][2]["objects"].pop(1),  # SentryA/Agent
        lambda r: r["physics_3d"][2]["objects"][0].update(contact_status="unavailable"),
        lambda r: r["probes"][2]["values"][f"{A}:position"].update(text="Vector3(9, 0, 0)"),
        lambda r: r["probes"][2]["values"].update({f"{B}:alive": False}),
        lambda r: r["motion_3d"][2]["objects"][-1].update(position=[3.0, 0.0, 11.0]),
    ):
        broken = copy.deepcopy(good)
        mutate(broken)
        assert check_pursuit(broken, *ARGS), mutate


def test_incomplete_or_misleading_pursuit():
    good = _result(IN_REACH, {}, {A: 1, B: 1})
    assert check_pursuit(good, A, A, P, 1.9, 720, 1140)
    assert check_pursuit(good, A, B, P, float("nan"), 720, 1140)
    for mutate in (
        lambda r: r["physics_3d"].pop(0),
        lambda r: r["physics_3d"].reverse(),
        lambda r: r["physics_3d"][1]["objects"][0].update(truncated=True),
        lambda r: r["physics_3d"][1]["objects"][0].update(contact_count=1),
        lambda r: r["physics_3d"][1]["objects"][0].update(contact_count=False),
        lambda r: r["physics_3d"][1]["objects"][0].update(position=[3, 0, 11]),
        lambda r: r["motion_3d"][0]["objects"][1].update(navigation_status="no_path"),
        lambda r: r["motion_3d"][1]["objects"][0].update(position=[float("nan"), 0, 0]),
        lambda r: r["probes"][1]["values"].update({f"{P}:position": [2, 0, 11]}),
        lambda r: r["probes"][2]["values"].update({f"{A}:attacks_landed": True}),
        lambda r: r["probes"][2]["values"].update({f"{P}:health": "0"}),
    ):
        broken = copy.deepcopy(good)
        mutate(broken)
        assert check_pursuit(broken, *ARGS)


def _renamed(result):
    """The same record with the property names another build of the game exposes."""
    for row in result["probes"]:
        values = row["values"]
        for node in (A, B, P):
            values[f"{node}:global_position"] = values.pop(f"{node}:position")
        for node in (A, B):
            values[f"{node}:attacks_made"] = values.pop(f"{node}:attacks_landed")
    return result


OTHER = {"position": "global_position", "hits": "attacks_made"}


def _counted(end_attacks=None, health=60, where=IN_REACH, contacts=None):
    result = _result(where, contacts or {}, end_attacks or {A: 2, B: 2}, health=health)
    result["probes"][1]["values"].update({f"{A}:attacks_landed": 1, f"{P}:health": 90})
    return result


def test_named_properties_and_damage_per_hit():
    assert check_pursuit(_counted(), *ARGS, damage=10) == []
    raw = _renamed(_counted())
    assert check_pursuit(raw, *ARGS, **OTHER, damage=10) == []
    assert check_pursuit(raw, *ARGS, damage=10)  # default names are absent
    assert check_pursuit(_counted(), *ARGS, **OTHER)
    for options in ({"damage": 0}, {"damage": True}, {"damage": float("inf")}, {"hits": ""}, {"position": None}):
        assert check_pursuit(_counted(), *ARGS, **options), options


def test_health_must_match_counted_hits():
    # One body reports hits that did no damage, or damage arrives from elsewhere.
    for end_attacks, health in (({A: 2, B: 2}, 80), ({A: 3, B: 1}, 50), ({A: 1, B: 3}, 70)):
        problems = check_pursuit(_counted(end_attacks, health), *ARGS, damage=10)
        assert any("does not match" in p for p in problems), problems
        assert check_pursuit(_counted(end_attacks, health), *ARGS) == []
    # Health stops at zero when the last hits overlap.
    assert check_pursuit(_counted({A: 6, B: 6}, 0), *ARGS, damage=10) == []


def test_counters_and_health_are_monotonic():
    lower = _counted()
    lower["probes"][2]["values"][f"{A}:attacks_landed"] = 0
    lower["probes"][1]["values"][f"{A}:attacks_landed"] = 3
    assert any("decreased" in p for p in check_pursuit(lower, *ARGS))
    healed = _counted()
    healed["probes"][1]["values"][f"{P}:health"] = 40
    assert any("health rose" in p for p in check_pursuit(healed, *ARGS))
    dead = _counted({A: 5, B: 6}, 0)
    dead["probes"][1]["values"].update({f"{P}:health": 0, f"{A}:attacks_landed": 5, f"{B}:attacks_landed": 5})
    assert any("after defeat" in p for p in check_pursuit(dead, *ARGS, damage=10))


def test_hit_counted_outside_reach():
    where = {A: [4.0, 0.0, 9.0], B: IN_REACH[B]}
    problems = check_pursuit(_result(where, {}, {A: 1, B: 1}), *ARGS)
    assert any(f"{A} attacks_landed increased outside reach" in p for p in problems)
    assert not any(f"{B} attacks_landed increased" in p for p in problems)


def test_queued_behind_teammate_despite_earlier_hits():
    where = {A: [2.18, 0.0, 9.28], B: [1.48, 0.0, 9.85]}
    for raw in (False, True):
        # A struck before the window and is now held behind B.
        stale = _result(where, {A: [B]}, {A: 4, B: 5})
        for row in stale["probes"]:
            row["values"][f"{A}:attacks_landed"] = 4
        # A struck once inside the window and was then pushed to the back.
        pushed = _result(where, {A: [B]}, {A: 1, B: 4}, health=50)
        pushed["motion_3d"][1]["objects"][0]["position"] = IN_REACH[A]
        pushed["physics_3d"][1]["objects"][0]["position"] = IN_REACH[A]
        pushed["probes"][1]["values"].update({f"{A}:position": {"type": "Vector3", "text": "Vector3(1.2, 0, 10)"},
                                              f"{A}:attacks_landed": 1})
        options = dict(OTHER, damage=10) if raw else {}
        for result, idle in ((stale, True), (pushed, False)):
            if raw:
                _renamed(result)
            problems = check_pursuit(result, *ARGS, **options)
            assert any("arrested outside reach" in p and "repeated" in p and A in p for p in problems), problems
            assert any("did not increase" in p for p in problems) is idle
            assert not any("outside reach at 2.78 at frame" in p for p in problems)


def test_malformed_samples_are_reported():
    good = _counted()
    for mutate in (
        lambda r: r["probes"].insert(1, None),
        lambda r: r["probes"][1].update(values=[1, 2]),
        lambda r: r["probes"][1].update(frame="900"),
        lambda r: r["probes"][1]["values"].update({f"{A}:position": {"type": "Vector3", "text": "Vector3(a, 0, 1)"}}),
        lambda r: r["probes"][1]["values"].update({f"{A}:position": {"type": "Vector3", "text": 7}}),
        lambda r: r["probes"][1]["values"].update({f"{B}:position": {"type": "Vector3", "text": "Vector3(1, 2)"}}),
        lambda r: r["probes"][1]["values"].update({f"{B}:attacks_landed": 1.0}),
        lambda r: r["probes"][1]["values"].update({f"{B}:attacks_landed": -1}),
        lambda r: r["probes"][1]["values"].update({f"{P}:health": float("nan")}),
        lambda r: r["motion_3d"][1].update(objects={}),
        lambda r: r["motion_3d"][1]["objects"].append(dict(r["motion_3d"][1]["objects"][0])),
        lambda r: r["motion_3d"][1]["objects"].insert(0, "Player"),
        lambda r: r["motion_3d"][1]["objects"][0].update(position="1,2,3"),
        lambda r: r["motion_3d"][1].update(status="error"),
        lambda r: r["physics_3d"][1]["objects"][0].update(contacts=[["Player"]]),
        lambda r: r["physics_3d"][1]["objects"][0].update(contacts=[{"collider": None}]),
        lambda r: r["physics_3d"][1].update(objects=None),
        lambda r: r.update(motion_3d={}),
    ):
        broken = copy.deepcopy(good)
        mutate(broken)
        problems = check_pursuit(broken, *ARGS, damage=10)
        assert problems and all(isinstance(p, str) for p in problems), mutate
