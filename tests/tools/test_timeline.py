"""Offline timeline checks and physics tick conversion, without launching a player."""
from copy import deepcopy
import json
import math
from pathlib import Path
import re
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from rah_timeline import normalize  # noqa: E402

RATES = [1, 24, 30, 50, 60, 72, 90, 120, 144, 240, 1000]
CLICK = {"mouse_button": 1, "position": [10, 20]}


def plan(*events, duration=1, **fields):
    return {"duration": duration, "timeline": list(events), **fields}


def press(**time):
    return {**time, "action": "use"}


def times(result):
    return [event["t"] for event in result["timeline"]]


def refused(value, hz=60):
    before = deepcopy(value)
    with pytest.raises(ValueError) as caught:
        normalize(value, hz)
    assert value == before
    return str(caught.value)


def player_frame(t, hz):
    """std::round for a nonnegative product."""
    part, whole = math.modf(t * hz)
    return int(whole) + (part >= 0.5)


@pytest.mark.parametrize("hz", RATES)
def test_every_tick_reaches_its_own_physics_frame(hz):
    ticks = range(min(2 * hz, 2000))
    result = normalize(plan(*(press(tick=n) for n in ticks), duration=2), hz)
    played = json.loads(json.dumps(result))
    assert [player_frame(t, hz) for t in times(played)] == list(ticks)
    assert times(result) == [n / hz for n in ticks]
    assert all("tick" not in event for event in result["timeline"])


def test_rate_is_the_physics_rate_and_not_the_render_rate():
    assert times(normalize(plan(press(tick=15), fps=60), 30)) == [0.5]


def test_seconds_stay_exactly_as_given():
    given = [0, 0.1, 0.123456789, 1 / 3]
    result = times(normalize(plan(*(press(t=t) for t in given)), 50))
    assert result == given and type(result[0]) is int


def test_result_is_an_independent_copy_with_other_fields():
    source = plan({"tick": 3, "call": "spawn", "args": {"tick": 9, "at": [1, 2]}}, press(t=0.5), fps=120,
                  probes=[{"path": "Body:position", "at": [0.5]}], expect=[{"tick": 4}], other=None)
    before = deepcopy(source)
    result = normalize(source, 30)
    assert source == before
    assert result == {**before, "timeline": [{"t": 0.1, "call": "spawn", "args": {"tick": 9, "at": [1, 2]}},
                                             press(t=0.5)]}
    result["timeline"][0]["args"]["at"].append(3)
    result["timeline"][1]["action"] = "changed"
    result["probes"][0]["at"].clear()
    assert source == before


def test_plan_without_events():
    source = {"probes": [{"path": "A:x"}]}
    result = normalize(source, 60)
    assert result == source and result["probes"] is not source["probes"]
    assert normalize({"timeline": []}, 60) == {"timeline": []}


def test_default_duration_is_five_seconds():
    assert times(normalize({"timeline": [press(tick=149)]}, 30)) == [149 / 30]
    assert "from 0 to 149 physics ticks (30 Hz)" in refused({"timeline": [press(tick=150)]}, 30)


def test_mixed_times_are_ordered_in_seconds():
    result = normalize(plan(press(tick=0), press(t=0.1), press(tick=3), press(t=0.1), press(tick=4)), 30)
    assert times(result) == [0, 0.1, 0.1, 0.1, 4 / 30]


def test_unordered_tick_names_a_move_and_a_range():
    message = refused(plan(press(tick=5), press(t=0.5), press(t=0.6), press(tick=10)), 50)
    assert message == ("timeline[3].tick (0.2 seconds) is earlier than timeline[2] (0.6 seconds); "
                       "move timeline[3] before timeline[1], or set tick from 30 to 49 physics ticks (50 Hz)")


def test_unordered_seconds_name_a_move_and_a_range():
    message = refused(plan(press(tick=15), press(t=0.25)), 30)
    assert message.startswith("timeline[1].t (0.25 seconds) is earlier than timeline[0] (0.5 seconds)")
    assert message.endswith(f"move timeline[1] before timeline[0], or set t from 0.5 to {29 / 30!r} seconds")


def test_same_physics_frame_can_still_be_out_of_order():
    # The player compares seconds before it rounds them.
    message = refused(plan(press(t=0.017), press(tick=1)), 60)
    assert "timeline[1].tick" in message and "set tick from 2 to 59" in message
    assert normalize(plan(press(tick=1), press(t=0.017)), 60)


def test_no_whole_tick_left():
    message = refused(plan(press(t=0.94), press(tick=9)), 10)
    assert "replace tick with t: 0.94 seconds" in message
    assert normalize(plan(press(t=0.94), press(t=0.94)), 10)


@pytest.mark.parametrize("hz,duration,last", [(60, 1, 59), (60, 1.01, 60), (30, 0.1, 2), (24, 0.5, 11), (60, 0.001, 0),
                                              (50, 0.14, 7), (144, 600, 86399)])
def test_last_tick_follows_the_rounded_up_duration(hz, duration, last):
    # 0.14 * 50 exceeds 7 in floating point, for the player as well.
    result = normalize(plan(press(tick=last), duration=duration), hz)
    assert times(result) == [last / hz] and last / hz <= duration
    message = refused(plan(press(tick=last + 1), duration=duration), hz)
    assert message.startswith(f"timeline[0].tick is outside the run, got {last + 1}; "
                              f"set tick from 0 to {last} physics ticks ({hz} Hz)")
    assert ("increase duration" in message) == (duration < 600)


def test_seconds_that_round_past_the_last_frame():
    assert normalize(plan(press(t=1.008), duration=1.01), 60)
    message = refused(plan(press(t=1.009), duration=1.01), 60)
    assert "rounds to physics tick 61, after the last tick 60, got 1.009" in message
    assert "set t from 0 to 1.0 seconds" in message
    assert "rounds to physics tick 30" in refused(plan(press(t=1)), 30)


def test_halves_round_up_without_floating_point_drift():
    below = math.nextafter(0.5, 0)
    assert normalize(plan(press(t=below)), 1)
    assert "rounds to physics tick 1, after the last tick 0" in refused(plan(press(t=0.5)), 1)


@pytest.mark.parametrize("hz", RATES)
@pytest.mark.parametrize("name", ["t", "tick"])
def test_suggested_limits_are_legal(hz, name):
    for duration in (0.001, 0.1, 0.35, 1, 1.01, 7.3):
        late = duration if name == "t" else math.ceil(duration * hz)
        if name == "t" and player_frame(late, hz) < math.ceil(duration * hz):
            late = duration * 1.5  # The whole duration is playable here.
        message = refused(plan(press(**{name: late}), duration=duration), hz)
        low, high = re.search(r"from (\S+) to (\S+) ", message).groups()
        for value in (low, high):
            assert normalize(plan(press(**{name: json.loads(value)}), duration=duration), hz)
        longer = float(re.search(r"at least (\S+) seconds", message)[1])
        assert normalize(plan(press(**{name: late}), duration=longer), hz)


@pytest.mark.parametrize("tick", [-1, 1.0, 1.5, True, None, "3", [3], math.nan, math.inf, 10**400, 60])
def test_bad_ticks(tick):
    message = refused(plan(press(t=0), press(tick=tick)))
    assert message.startswith("timeline[1].tick ") and "set tick from 0 to 59 physics ticks (60 Hz)" in message
    assert len(message) < 300


@pytest.mark.parametrize("t", [-0.1, True, None, "0.5", [0.5], math.nan, math.inf, -math.inf, 10**400, 1.5])
def test_bad_seconds(t):
    message = refused(plan(press(t=0), press(t=t)))
    assert message.startswith("timeline[1].t ") and "set t from 0 to 0.98333" in message and "seconds" in message
    assert len(message) < 300


@pytest.mark.parametrize("time", [{}, {"t": 0, "tick": 0}, {"t": None, "tick": 3}])
def test_one_time_per_event(time):
    message = refused(plan(press(tick=0), press(**time)), 30)
    assert message == "timeline[1] needs exactly one time: t (seconds) or tick (whole physics ticks at 30 Hz)"


VALID = [
    {"action": "use", "pressed": False, "strength": 0.5}, {"action": "use", "strength": 0},
    {"key": "A"}, {"key": "Ctrl+A", "pressed": False},
    CLICK, {**CLICK, "mouse_button": 9.0, "pressed": False, "position_space": "viewport"},
    {"mouse_motion": True, "position": [-5, 1e7]},
    {"scroll": "down", "position": [0.5, 1], "position_space": "normalized", "factor": 2.5},
    {"touch": 31, "position": [1, 2]},
    {"joy_button": 0}, {"joy_button": 127, "device": 255, "pressed": False},
    {"call": "spawn", "args": {}}, {"call": "spawn", "args": {"action": "x", "deep": [None]}},
]


@pytest.mark.parametrize("event", VALID)
@pytest.mark.parametrize("time", [{"t": 0.5}, {"tick": 25}])
def test_valid_inputs(event, time):
    assert normalize(plan({**time, **event}), 50)["timeline"] == [{"t": 0.5, **event}]


@pytest.mark.parametrize("event,field,part", [
    ({}, "", "it has none"),
    ({"action": "use", "key": "A"}, "", "it has action, key"),
    ({"action": ""}, ".action", "nonempty string"),
    ({"action": 3}, ".action", "nonempty string"),
    ({"key": ""}, ".key", "nonempty string"),
    ({"action": "use", "pressed": 1}, ".pressed", "true or false"),
    ({"action": "use", "strength": 1.1}, ".strength", "from 0 to 1, got 1.1"),
    ({"action": "use", "strength": True}, ".strength", "from 0 to 1"),
    ({"key": "A", "strength": 1}, ".strength", "only valid for action"),
    ({"action": "use", "position": [1, 2]}, ".position", "only valid for pointer events"),
    ({"action": "use", "position_space": "window"}, ".position_space", "only valid for pointer events"),
    ({"action": "use", "device": 0}, ".device", "only valid for joy_button"),
    ({"action": "use", "args": {}}, ".args", "only valid for call"),
    ({**CLICK, "mouse_button": 0}, ".mouse_button", "integer from 1 to 9"),
    ({**CLICK, "mouse_button": 1.5}, ".mouse_button", "integer from 1 to 9"),
    ({**CLICK, "factor": 1}, ".factor", "only valid for scroll"),
    ({"mouse_button": 1}, ".position", "is missing; it must be [x, y] in pixels"),
    ({**CLICK, "position": [1]}, ".position", "[x, y] in pixels"),
    ({**CLICK, "position": [1, math.nan]}, ".position", "[x, y] in pixels"),
    ({**CLICK, "position": "12"}, ".position", "[x, y] in pixels"),
    ({**CLICK, "position": [1, 2], "position_space": "normalized"}, ".position", "viewport fractions from 0 to 1"),
    ({**CLICK, "position_space": ["window"]}, ".position_space", "window, viewport, normalized"),
    ({"mouse_motion": False, "position": [1, 2]}, ".mouse_motion", "must be true"),
    ({"mouse_motion": True, "position": [1, 2], "pressed": True}, ".pressed", "press or release"),
    ({"scroll": "in", "position": [1, 2]}, ".scroll", "up, down, left, right"),
    ({"scroll": "up", "position": [1, 2], "factor": 0}, ".factor", "greater than 0"),
    ({"scroll": "up", "position": [1, 2], "pressed": True}, ".pressed", "press or release"),
    ({"touch": 32, "position": [1, 2]}, ".touch", "integer from 0 to 31"),
    ({"joy_button": 128}, ".joy_button", "integer from 0 to 127"),
    ({"joy_button": 1, "device": 256}, ".device", "integer from 0 to 255"),
    ({"call": "spawn"}, "", "add args"),
    ({"call": "spawn", "args": []}, ".args", "must be an object"),
    ({"call": "", "args": {}}, ".call", "nonempty string"),
    ({"call": "spawn", "args": {}, "pressed": True}, "", "remove pressed"),
    ({"action": "use", "frame": 3}, "", "no field 'frame'; it takes: t, tick, action"),
])
def test_malformed_inputs(event, field, part):
    message = refused(plan(press(tick=0), {"tick": 1, **event}))
    assert re.match(re.escape("timeline[1]" + field) + r"[ :]", message) and part in message


def test_fingers_are_tracked_across_events():
    down, up = {"touch": 2, "position": [1, 2]}, {"touch": 2, "position": [1, 2], "pressed": False}
    drag = {"touch_drag": 2, "position": [3, 4]}
    events = [{"tick": i, **event} for i, event in enumerate([down, drag, up, down])]
    assert normalize(plan(*events), 30)
    assert refused(plan(events[0], {"tick": 1, **down})).startswith("timeline[1].touch: finger 2 is already down")
    assert refused(plan({"tick": 0, **drag})).startswith("timeline[0].touch_drag: finger 2 is not down")
    assert refused(plan(*events[:3], {"tick": 3, **up})).startswith("timeline[3].touch: finger 2 is not down")


@pytest.mark.parametrize("value,part", [
    ([], "plan object"), (None, "plan object"),
    ({"timeline": None}, "timeline must be an array"), ({"timeline": {}}, "timeline must be an array"),
    ({"timeline": [press(t=0), "use"]}, "timeline[1] must be an object"),
    (plan(duration=0), "duration"), (plan(duration=601), "duration"), (plan(duration=True), "duration"),
    (plan(duration=math.nan), "duration"),
])
def test_malformed_plans(value, part):
    assert part in refused(value)


def test_event_limit():
    assert len(normalize(plan(*[press(tick=1)] * 10000), 60)["timeline"]) == 10000
    assert "10001 events; use at most 10000" in refused(plan(*[press(tick=1)] * 10001))


@pytest.mark.parametrize("hz", [0, -60, 60.0, True, None])
def test_bad_rate(hz):
    assert "physics rate must be a positive integer in Hz" in refused(plan(press(tick=1)), hz)
