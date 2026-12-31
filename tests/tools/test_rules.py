"""Learn replayable checks from two recorded runs without launching a player."""
from copy import deepcopy
import json
from pathlib import Path
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_check  # noqa: E402
from rah_rules import generate_rules  # noqa: E402

SCORE = "GameState.score"
TOLERANCE = 1e-5


def plan(*paths, times=(0, 1)):
    return {"duration": 1, "fps": 60,
            "timeline": [{"t": 0.1, "action": "use", "pressed": True},
                         {"t": 0.2, "action": "use", "pressed": False}],
            "probes": [{"path": path, "at": list(times)} for path in paths]}


def run(*samples):
    return {"ok": True, "exit_code": 0, "ended_by": "duration", "errors": [], "warnings": [], "calls": [],
            "fps": 60, "physics_fps": 20, "frames": 20,
            "probes": [{"frame": frame, "t": frame / 20, "values": values} for frame, values in samples]}


def test_stable_changes_round_trip_and_detect_a_regression():
    start = {SCORE: 0, "Gate:open": False, "HUD:text": "Ready", "Player:position:x": 0.0}
    finish = {SCORE: 10, "Gate:open": True, "HUD:text": "Open", "Player:position:x": 3.5}
    plans = [plan(*start)]
    first = [run((0, start), (20, finish))]
    second = [run((0, start), (20, {**finish, "Player:position:x": 3.500001}))]
    original = deepcopy((plans, first, second))
    generated = generate_rules(plans, first, second, TOLERANCE)
    assert (plans, first, second) == original
    assert generated[0] is not plans[0]

    checked, = json.loads(json.dumps(generated, allow_nan=False))
    native, aliases = rah_check.player_plan(checked)
    assert native == plans[0] and not aliases
    rules = checked["expect"]
    assert {r["path"] for r in rules if r["at"] == 1 and r["op"] == "eq"} == set(finish)
    for recorded in (first[0], second[0]):
        observations, failures = rah_check.evaluate(rules, recorded, TOLERANCE)
        assert not failures and len(observations) == len(rules)
        assert all(row["status"] == "pass" for row in observations)
    regression = run((0, start), (20, {**finish, SCORE: 0}))
    _, failures = rah_check.evaluate(rules, regression, TOLERANCE)
    assert [(f["path"], f["frame"], f["reason"]) for f in failures] == [(SCORE, 20, "mismatch")]


def test_rule_order_is_independent_of_probe_value_key_order():
    start = {SCORE: 0, "Gate:open": False, "Cart:cargo": "empty"}
    finish = {SCORE: 1, "Gate:open": True, "Cart:cargo": "red"}
    a = run((0, start), (20, finish))
    b = run((0, dict(reversed(start.items()))), (20, dict(reversed(finish.items()))))
    other = run((0, {SCORE: 0}), (20, {SCORE: 5}))
    plans = [plan(*start), plan(SCORE)]
    checked = generate_rules(plans, [a, other], [b, deepcopy(other)], TOLERANCE)
    assert checked == generate_rules(plans, [b, other], [a, deepcopy(other)], TOLERANCE)
    assert [rah_check.player_plan(item)[0] for item in checked] == plans
    for item, recorded in zip(checked, [a, other]):
        assert item["expect"] and not rah_check.evaluate(item["expect"], recorded, TOLERANCE)[1]


def test_unstable_readings_do_not_hide_reproducible_changes():
    start = {SCORE: 0, "Dice:roll": 0, "Door:open": False}
    first = run((0, start), (20, {SCORE: 10, "Dice:roll": 3, "Door:open": True}))
    second = run((0, start), (20, {SCORE: 10, "Dice:roll": 4, "Door:open": 1}))
    checked, = generate_rules([plan(*start)], [first], [second], TOLERANCE)
    assert [r["path"] for r in checked["expect"] if r["at"] == 1] == [SCORE]


def test_repeated_readings_do_not_duplicate_a_change():
    source = plan(SCORE, times=(0, 0.5, 1))
    recorded = run((0, {SCORE: 0}), (10, {SCORE: 10}), (20, {SCORE: 10}))
    checked, = generate_rules([source], [recorded], [deepcopy(recorded)], TOLERANCE)
    changed, = [r for r in checked["expect"] if r["value"] == 10]
    assert changed["at"] in (0.5, 1)


@pytest.mark.parametrize("fault", [
    {"ok": False}, {"exit_code": 1}, {"errors": [{"message": "script error"}]},
    {"truncated": True}, {"probes": []},
])
@pytest.mark.parametrize("side", [0, 1])
def test_both_recordings_must_be_trustworthy(fault, side):
    good = run((0, {SCORE: 0}), (20, {SCORE: 10}))
    batches = [[good], [deepcopy(good)]]
    batches[side][0].update(fault)
    with pytest.raises(ValueError):
        generate_rules([plan(SCORE)], *batches, TOLERANCE)


def test_missing_result_cannot_silently_drop_a_plan():
    good = run((0, {SCORE: 0}), (20, {SCORE: 10}))
    with pytest.raises(ValueError):
        generate_rules([plan(SCORE), plan(SCORE)], [good, good], [good], TOLERANCE)


def test_no_shared_sample_is_not_evidence_of_null():
    first = run((0, {"Cart:cargo": None}))
    second = run((20, {"Cart:cargo": None}))
    with pytest.raises(ValueError):
        generate_rules([plan("Cart:cargo")], [first], [second], TOLERANCE)


@pytest.mark.parametrize("before,after", [
    ([0, 0], [3, 4]),
    ({"type": "Vector2", "text": "(0, 0)"}, {"type": "Vector2", "text": "(3, 4)"}),
    ("<absolute path>/old", "<absolute path>/new"),
])
def test_unsupported_or_redacted_values_cannot_become_rules(before, after):
    path = "Player:target"
    recorded = run((0, {path: before}), (20, {path: after}))
    with pytest.raises(ValueError):
        generate_rules([plan(path)], [recorded], [deepcopy(recorded)], TOLERANCE)


def test_existing_expectations_are_never_replaced():
    source = dict(plan(SCORE), expect=[{"at": 1, "path": SCORE, "op": "ge", "value": 5}])
    recorded = run((0, {SCORE: 0}), (20, {SCORE: 10}))
    with pytest.raises(ValueError):
        generate_rules([source], [recorded], [deepcopy(recorded)], TOLERANCE)


def test_many_changes_produce_at_most_128_runnable_rules_per_plan():
    paths = [f"Switch{i}:active" for i in range(128)]
    source = plan(*paths, times=(0, 0.5, 1))
    off, on = dict.fromkeys(paths, False), dict.fromkeys(paths, True)
    recorded = run((0, off), (10, on), (20, off))
    checked, = generate_rules([source], [recorded], [deepcopy(recorded)], TOLERANCE)
    rules = checked["expect"]
    assert len(rules) == len({(r["path"], r["at"]) for r in rules}) == 128
    rah_check.player_plan(checked)
    assert not rah_check.evaluate(rules, recorded, TOLERANCE)[1]
