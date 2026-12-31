"""Check a plan's input timeline before playback and turn physics ticks into seconds.

An event gives its time once: as t (seconds, never converted) or as tick (whole physics
ticks). The rules follow parse_inputs in engine/modules/rah/rah_game.cpp. The names of keys,
input actions and registered game calls depend on the player, which still checks them.
"""

from __future__ import annotations

from bisect import bisect_right
from copy import deepcopy
import math
from reprlib import repr as show  # Bounded, since a message can quote any plan value.

MAX_EVENTS = 10000
MAX_PROBES = 128
MAX_TIMES = 10000
MAX_SECONDS = 600
KINDS = ("action", "key", "mouse_button", "mouse_motion", "scroll", "touch", "touch_drag", "joy_button", "call")
POINTERS = {"mouse_button", "mouse_motion", "scroll", "touch", "touch_drag"}
FIELDS = ("t", "tick", *KINDS, "pressed", "strength", "factor", "position", "position_space", "device", "args")
INTEGERS = {"mouse_button": (1, 9), "touch": (0, 31), "touch_drag": (0, 31), "joy_button": (0, 127), "device": (0, 255)}
WHEEL = ("up", "down", "left", "right")
SPACES = ("window", "viewport", "normalized")


def _number(value, low, high):
    return type(value) in (int, float) and low <= value <= high  # False for NaN.


def player_seconds(t):
    """Redot reads the first 18 mantissa digits of a JSON number, including the leading zero."""
    if type(t) is int or t == 0:
        return t
    mantissa, _, exponent = repr(t).partition("e")
    whole, _, fraction = mantissa.partition(".")
    digits = (whole + fraction)[:18]
    places = len(digits) - len(whole) - int(exponent or 0)
    return float(digits) / 10**places if places <= 308 else 0.0


def player_frame(t, hz):
    """Round to the nearest physics tick, with halves up, as the player does."""
    frames = player_seconds(t) * hz
    whole = math.floor(frames)
    return whole + (frames - whole >= 0.5)


class TimelineError(ValueError):
    """Keep the player's structured timing diagnostics when rejecting a command locally."""

    def __init__(self, message, **details):
        super().__init__(message)
        self.details = dict(details, guidance=message)


def check_probes(probes, duration, hz=None):
    if not isinstance(probes, list) or len(probes) > MAX_PROBES:
        raise ValueError(f"probes must be an array of at most {MAX_PROBES}")
    seen = {}
    for i, probe in enumerate(probes):
        if not isinstance(probe, dict) or not isinstance(probe.get("path"), str) or not probe["path"]:
            raise ValueError(f"probes[{i}] needs a path")
        path = probe["path"]
        label = f"probes[{i}]"
        if probe.keys() - {"path", "every", "at"}:
            raise ValueError(f"{label} takes a path and optional at or every in seconds")
        if path in seen:
            raise TimelineError(f"{label} repeats a path. Merge times into probes[{seen[path]}].",
                                argument=label + ".path", reason="duplicate_path", first_index=seen[path])
        seen[path] = i
        if "every" in probe:
            if "at" in probe:
                raise TimelineError(f"{label} needs either every or at", argument=label, reason="every_and_at")
            minimum = 1 / hz - 1e-17 if hz else 0
            if not _number(probe["every"], minimum, 600) or not probe["every"]:
                raise TimelineError(f"{label}.every must be a positive interval of at least one physics tick "
                                    "and at most 600 seconds", argument=label + ".every", reason="outside_range")
            continue
        at = probe.get("at", [])
        if not isinstance(at, list) or len(at) > MAX_TIMES:
            raise ValueError(f"{label}.at must list at most {MAX_TIMES} times")
        for j, t in enumerate(at):
            if not _number(t, 0, duration):
                field = f"{label}.at[{j}]"
                raise TimelineError(f"{field} must be from 0 to {duration} seconds", argument=field,
                                    reason="outside_duration", at_index=j, duration=duration)


def _time(event, label, hz, duration, times, timeline):
    """Return the event's time in seconds. times holds those of all earlier events."""
    if ("t" in event) == ("tick" in event):
        units = f"t (seconds) or tick (whole physics ticks at {hz} Hz)" if hz else "t (seconds)"
        raise ValueError(f"{label} needs exactly one time: {units}")
    name = "tick" if "tick" in event else "t"
    value, previous = event[name], times[-1] if times else 0
    if hz is None:
        if name == "tick":
            raise ValueError(f"{label}.tick physics rate must be a positive integer in Hz. "
                             "Use t in seconds with feature overrides.")
        if not _number(value, previous, duration):
            raise ValueError(f"{label}.t must be from {previous} to {duration} seconds")
        return value
    last = max(1, math.ceil(player_seconds(duration) * hz)) - 1
    if name == "tick":
        low = max(0, math.floor(previous * hz) - 1)
        while low / hz < previous:
            low += 1
        hint = (f"set tick from {low} to {last} physics ticks ({hz} Hz)" if low <= last else
                f"replace tick with t: {previous!r} seconds, since no whole tick is left after the previous event")
        typed, inside = type(value) is int, type(value) is int and 0 <= value <= last
        problem = "is outside the run" if typed else "must be a nonnegative integer"
    else:
        hint = f"set t from {previous!r} to {max(previous, last / hz)!r} seconds"
        typed = type(value) in (int, float)
        inside = _number(value, 0, duration) and player_frame(value, hz) <= last
        problem = "is outside the run" if typed else "must be a number of seconds"
        if _number(value, 0, duration) and not inside:
            problem = f"rounds to physics tick {player_frame(value, hz)}, after the last tick {last}"
    if not inside:
        if name == "t" and type(value) is int and duration < value <= last:
            hint += f". If you meant physics ticks, use tick: {value} instead of t"
        if typed and _number(value, 0, MAX_SECONDS * (hz if name == "tick" else 1)):
            needed = ((value if name == "tick" else player_frame(value, hz)) + 1) / hz
            if needed <= MAX_SECONDS:
                hint += f", or increase duration to at least {needed!r} seconds"
        message = f"{label}.{name} {problem}, got {show(value)}; {hint}"
        if not typed:
            raise ValueError(message)
        reason = "outside_duration" if name == "t" and not _number(value, 0, duration) else "outside_frames"
        raise TimelineError(message, argument=f"{label}.{name}", reason=reason, index=len(times),
                            duration=duration, frames=last + 1, physics_fps=hz)
    t = value / hz if name == "tick" else value
    if t < previous:
        before = bisect_right(times, t)
        unordered, latest = [], previous
        for i in range(len(times), len(timeline)):
            entry = timeline[i]
            if not isinstance(entry, dict):
                continue
            at = entry["tick"] / hz if _number(entry.get("tick"), 0, last) else entry.get("t")
            if _number(at, 0, duration):
                if at < latest:
                    unordered.append(i)
                latest = max(latest, at)
        raise TimelineError(f"{label}.{name} ({t!r} seconds) is earlier than timeline[{len(times) - 1}] "
                            f"({previous!r} seconds); move {label} before timeline[{before}], or {hint}",
                            argument=f"{label}.{name}", index=len(times), reason="unordered", move_before=before,
                            unordered_count=len(unordered), unordered_indices=unordered[:32], previous_t=previous, t=t)
    return t


def _check_input(event, label, touches):
    """Check everything except the time. touches holds the fingers that are down."""
    kinds = [kind for kind in KINDS if kind in event]
    if len(kinds) != 1:
        raise ValueError(f"{label} needs exactly one of {', '.join(KINDS)}; it has {', '.join(kinds) or 'none'}")
    kind = kinds[0]

    def require(valid, field, rule):
        if not valid:
            raise ValueError(f"{label}.{field} {rule}, got {show(event[field])}")

    def only(field, allowed, users):
        if field in event and not allowed:
            raise ValueError(f"{label}.{field} is only valid for {users}; remove it from this {kind} event")

    only("args", kind == "call", "call")
    if kind == "call":
        extra = [field for field in event if field not in ("t", "tick", "call", "args")]
        if extra or "args" not in event:
            raise ValueError(f"{label} needs exactly a time, call and args; " +
                             (f"remove {', '.join(extra)}" if extra else "add args: {} for a call without arguments"))
        require(isinstance(event["args"], dict), "args", "must be an object")
    only("strength", kind == "action", "action")
    only("factor", kind == "scroll", "scroll")
    only("device", kind == "joy_button", "joy_button")
    only("position_space", kind in POINTERS, "pointer events")
    only("position", kind in POINTERS, "pointer events")
    only("pressed", kind not in ("mouse_motion", "scroll", "touch_drag"), "events that press or release")

    if kind in ("action", "key", "call"):
        require(isinstance(event[kind], str) and event[kind], kind, "must be a nonempty string")
    if kind == "mouse_motion":
        require(event[kind] is True, kind, "must be true")
    if kind == "scroll":
        require(event[kind] in WHEEL, kind, "must be one of " + ", ".join(WHEEL))
    for field, (low, high) in INTEGERS.items():
        if field in event:
            value = event[field]
            require(_number(value, low, high) and value == int(value), field, f"must be an integer from {low} to {high}")
    if "pressed" in event:
        require(type(event["pressed"]) is bool, "pressed", "must be true or false")
    if "strength" in event:
        require(_number(event["strength"], 0, 1), "strength", "must be a number from 0 to 1")
    if "factor" in event:
        require(_number(event["factor"], 0, 1e7) and event["factor"] > 0, "factor",
                "must be a number greater than 0 and at most 1e7")

    if kind in POINTERS:
        space = event.get("position_space", "window")
        if "position_space" in event:
            require(space in SPACES, "position_space", "must be one of " + ", ".join(SPACES))
        low, high, unit = (0, 1, "viewport fractions") if space == "normalized" else (-1e7, 1e7, "pixels")
        rule = f"must be [x, y] in {unit} from {low:g} to {high:g}"
        if "position" not in event:
            raise ValueError(f"{label}.position is missing; it {rule}")
        point = event["position"]
        require(isinstance(point, list) and len(point) == 2 and all(_number(x, low, high) for x in point),
                "position", rule)

    if kind in ("touch", "touch_drag"):
        finger = int(event[kind])
        press = kind == "touch" and event.get("pressed", True)
        if press and finger in touches:
            raise ValueError(f"{label}.touch: finger {finger} is already down; release it first with pressed: false")
        if not press and finger not in touches:
            raise ValueError(f"{label}.{kind}: finger {finger} is not down; press it first with touch: {finger}")
        if press:
            touches.add(finger)
        elif kind == "touch":
            touches.remove(finger)


def normalize(plan: dict, hz: int | None) -> dict:
    """Return a copy of plan whose timeline events all have t in seconds.

    hz is the project's physics rate, not the plan's fps (its render rate). Raise ValueError
    for the first event that the player would refuse. Other plan fields are copied unchecked.
    """
    if hz is not None and (type(hz) is not int or hz < 1):
        raise ValueError(f"physics rate must be a positive integer in Hz, got {show(hz)}")
    if not isinstance(plan, dict):
        raise ValueError("expected a plan object")
    if "timeline" not in plan:
        return deepcopy(plan)
    duration, timeline = plan.get("duration", 5), plan["timeline"]
    if not _number(duration, 0.000001, MAX_SECONDS):
        raise ValueError(f"duration must be a number from 0.000001 to {MAX_SECONDS} seconds, got {show(duration)}")
    if not isinstance(timeline, list):
        raise ValueError("timeline must be an array of events")
    if len(timeline) > MAX_EVENTS:
        raise ValueError(f"timeline has {len(timeline)} events; use at most {MAX_EVENTS}")
    events, times, touches = [], [], set()
    for i, event in enumerate(timeline):
        label = f"timeline[{i}]"
        if not isinstance(event, dict):
            raise ValueError(f"{label} must be an object, got {show(event)}")
        for field in event:
            if field not in FIELDS:
                raise ValueError(f"{label} has no field {show(field)}; it takes: {', '.join(FIELDS)}")
        times.append(_time(event, label, hz, duration, times, timeline))
        _check_input(event, label, touches)
        events.append({"t": times[-1], **{key: value for key, value in event.items() if key not in ("t", "tick")}})
    return deepcopy({**plan, "timeline": events})
