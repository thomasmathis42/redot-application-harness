"""Add standard input combinations that the seed cases of rah_scenarios.py leave out.

The cases only record observations. None of them implies that a difference is an error.
"""

from __future__ import annotations

import math

from rah_scenarios import (CHANGE, CLOCK_WORDS, DIRECTIONS, DURATION, HELD, OPPOSITE, PRESS, RELEASE,
                           RESTART_WORDS, SAMPLES, VIEW, _case, _direction_sets, _expiry, _heading,
                           _held_values, _number, _tokens, _track)

MODIFIER_WORDS = {"boost", "sprint", "run", "dash", "turbo", "nitro", "accelerate"}
TICK_WORDS = CLOCK_WORDS | {"tick", "ticks", "frame", "frames"}
MAX_BLOCKED = 2
MAX_WAIT = 30  # Seconds. The same bound as for a seconds-based clock.


def _tracks(directions, alone, idle):
    """Return {direction: track} for the node that answers to the most directions."""
    best, score = {}, (0, 0.0)
    for path in idle[PRESS]:
        if not path.endswith(":position:x"):
            continue
        node = path.removesuffix(":position:x")
        tracks = {direction: _track(alone[name], idle, node) for direction, name in directions.items()}
        moved = [track for track in tracks.values() if _heading(track)]
        found = len(moved), sum(math.hypot(*track[1]) for track in moved)
        if found > score:
            best, score = tracks, found
    return best


def _tick_clocks(values, fps):
    """Return {path: (is named as a clock, expiry in seconds)} for values losing one per physics tick."""
    frames = {t: math.floor(t * fps + 0.5) for t in HELD}
    clocks = {}
    for path, value in values[PRESS].items():
        name = path.split(":", 1)[-1]
        named = bool(TICK_WORDS.intersection(_tokens(name)))
        # A vector component is motion, and so may be an unnamed fraction.
        if fps <= 1 or ":" in name or not _number(value) or not (named or type(value) is int):
            continue
        if all(_number(values[t].get(path)) and abs(value - values[t][path] - (frames[t] - frames[PRESS])) <= CHANGE
               for t in HELD):
            clocks[path] = named, (frames[PRESS] + value) / fps
    return clocks


def input_gaps(cases: list[dict], results: list[dict]) -> list[dict]:
    """Return at most five further cases, based on successful idle and single runs.

    In order: a direction blocked at the start together with a movement modifier, both
    directions of an axis together, and a restart just after a countdown in physics ticks.
    """
    if len(cases) != len(results):
        raise ValueError("expected one result per case")
    idle, fps, alone, probes, catalog = None, 0, {}, {}, []
    for case, result in zip(cases, results):
        if case["kind"] not in ("idle", "single"):
            continue
        catalog += case["actions"]
        values = _held_values(case, result)
        if values and case["kind"] == "idle" and idle is None:
            idle, fps = values, result["physics_fps"]
        elif values and case["kind"] == "single":
            name = case["actions"][0]
            alone[name] = values
            probes[name] = [probe["path"] for probe in case["plan"]["probes"]]
    if idle is None:
        return []

    # Name the directions from every seed, since one failed run must not change their meaning.
    sets = _direction_sets(list(dict.fromkeys(catalog)))
    directions = {direction: name for direction, name in (sets[0] if sets else {}).items() if name in alone}
    words = {name: set(_tokens(name)) for name in alone}
    modifiers = [name for name in alone if words[name] & MODIFIER_WORDS
                 and not words[name] & (DIRECTIONS.keys() | VIEW)]
    tracks = _tracks(directions, alone, idle)
    headings = {direction for direction, track in tracks.items() if _heading(track)}
    rows = []

    # Only the opposite direction shows that this axis moves the node at all.
    blocked = [direction for direction, track in tracks.items()
               if track and direction not in headings and OPPOSITE[direction] in headings]
    for modifier, direction in [(m, d) for m in modifiers for d in blocked][:MAX_BLOCKED]:
        rows.append(("blocked", [(directions[direction], PRESS, RELEASE), (modifier, PRESS, RELEASE)],
                     DURATION, SAMPLES))

    for direction, name in directions.items():
        other = directions.get(OPPOSITE[direction])
        if other and direction in ("right", "up", "forward"):
            rows.append(("cancel", [(name, PRESS, RELEASE), (other, PRESS, RELEASE)], DURATION, SAMPLES))

    restart = next((name for name in alone if words[name] & RESTART_WORDS and not words[name] & VIEW), None)
    clocks = {path: clock for path, clock in _tick_clocks(idle, fps).items() if DURATION < clock[1] <= MAX_WAIT}
    if restart and clocks:
        # Prefer a named clock, then a round clock over a shorter cooldown.
        path = max(clocks, key=clocks.get)
        end = math.ceil(clocks[path][1] * 10 - 1e-6) / 10
        # adapt() already restarts after a clock in seconds that runs at least this long.
        if (_expiry(idle) or 0) < end - 0.1:
            # Leave the start and spend a resource, so that a missed reset is observable.
            steady = [name for name in alone if _tick_clocks(alone[name], fps).get(path) == clocks[path]]
            move = next((directions[d] for d in directions if d in headings and directions[d] in steady), None)
            spend = next((name for name in modifiers if name in steady), None)
            holds = [(move, PRESS, RELEASE)] if move else []
            holds += [(spend, 0.4, 0.8)] if spend else []
            start = round(end + 0.2, 1)
            holds.append((restart, start, round(start + 0.1, 1)))
            duration = float(math.ceil(start + 0.5))
            samples = sorted({*SAMPLES, round(end - 0.2, 1), start, round(start + 0.2, 1), duration})
            rows.append(("expired", holds, duration, samples))

    seen, extra = [case["plan"]["timeline"] for case in cases], []
    for name, holds, duration, samples in rows:
        actions = [action for action, *_ in holds]
        # Leave out probes that did not survive one of these inputs.
        paths = [path for path in probes[actions[0]] if all(path in probes[action] for action in actions)]
        if not paths:
            continue
        case = _case("sequence", name, actions, holds, paths, duration, samples)
        if case["plan"]["timeline"] not in seen:
            seen.append(case["plan"]["timeline"])
            extra.append(case)
    return extra
