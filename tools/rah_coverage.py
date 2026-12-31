"""Spend adaptive cases on untried input combinations and measured interaction ranges."""

from __future__ import annotations

import math

from rah_boundaries import boundaries
from rah_inputs import input_gaps
from rah_scenarios import (CONTROL_WORDS, DURATION, PRESS, RESTART_WORDS, VIEW,
                           _case, _direction_sets, _held_values, _number, _tokens)
from rah_travel import travel


def _route(axis, paths, name, visits):
    """Use whole physics ticks. A sample at the press still shows the previous state."""
    hz = axis["hz"]
    frame, position = round(PRESS * hz), 0
    holds, samples = [], {0, frame}
    for destination, action, length in visits:
        if destination != position:
            direction = axis["forward" if destination > position else "reverse"]
            arrival = frame + abs(destination - position)
            holds.append((direction, frame / hz, arrival / hz))
            samples.update((arrival - 1, arrival))
            frame, position = arrival + 1, destination
        if action:
            holds.append((action, frame / hz, (frame + length) / hz))
            samples.update(range(frame, frame + length + 1))
            frame += length + 1
    if not holds:
        return None
    duration = max(DURATION, math.ceil(frame / hz + PRESS))
    if duration > 30:
        return None
    actions = list(dict.fromkeys(a for a, _, _ in holds))
    kept = [p for p in paths[axis["forward"]] if all(p in paths[a] for a in actions)]
    if axis["path"] not in kept:
        return None
    times = [tick / hz for tick in sorted(samples)] + [duration]
    return _case("sequence", name, actions, holds, kept, duration, times)


def _approach(target):
    return target["edge_tick"] if target["edge_tick"] is not None else target["center_tick"]


def _route_gaps(axis, paths):
    """Test the direct approach separately from interactions that can change state en route."""
    targets = axis["targets"]
    goal = next((t for t in reversed(targets) if t["action"]), targets[-1])
    earlier = targets[:targets.index(goal)][:3]
    end, action = goal["center_tick"], goal["action"]
    direct = [(_approach(t), None, 0) for t in earlier if not t["action"] and _approach(t) < _approach(goal)]
    yield _route(axis, paths, "approach", direct + [(_approach(goal), action, 1)])

    switches = [t for t in earlier if t["action"]]
    if switches:
        # Tap well inside each range, so neither a repeat while held nor a wrong
        # edge can undo the change before the goal.
        taps = [(t["center_tick"], t["action"], 1) for t in switches]
        yield _route(axis, paths, "switch", taps + [(end, action, 1)])
    else:
        yield _route(axis, paths, "hold", [(end, action, 2)])

    # A direct attempt and a changed-state attempt both leave a gap: trying
    # the same interaction again after returning for another pickup or switch.
    if action:
        cycle = [(end, action, 1)]
        cycle.extend((t["center_tick"], t["action"], 1) for t in reversed(earlier))
        if len(cycle) == 1:
            cycle.append((0, None, 0))
        cycle.append((end, action, 1))
        restart = next((a for a in paths if RESTART_WORDS.intersection(_tokens(a))
                        and not VIEW.intersection(_tokens(a))), None)
        if restart:
            cycle.append((end, restart, 1))
        yield _route(axis, paths, "return", cycle)


    # A goal may end play or lock the switch. Hold from a fresh start, inside
    # the range even if its comparison excludes the edge.
    for i, target in enumerate(switches):
        yield _route(axis, paths, f"hold-{i}", [(target["center_tick"], target["action"], 2)])


def _neighbors(axis, paths):
    # Keep each press independent. A successful interaction may consume an item.
    for i, target in enumerate(reversed(axis["targets"])):
        edge = target["edge_tick"]
        if edge is None:
            continue
        for delta in (0, -1, 1):
            if edge + delta >= 0:
                yield _route(axis, paths, f"range-{i}{delta:+d}", [(edge + delta, target["action"], 1)])


def expand(project, catalog, seeds, runs):
    """Source hints choose inputs only. Observations and trusted expectations decide outcomes."""
    paths = {}
    for case, run in zip(seeds, runs):
        if case["kind"] == "single" and _held_values(case, run):
            paths[case["actions"][0]] = [p["path"] for p in case["plan"]["probes"]]
    directions = {a for group in _direction_sets(paths) for a in group.values()}
    hints = []
    for hint in boundaries(project, catalog.get("scripts", {}), catalog["actions"]):
        action = hint["action"]
        if action:
            if action not in paths or (CONTROL_WORDS | RESTART_WORDS).intersection(_tokens(action)):
                continue
            if action in directions:
                hint = dict(hint, action=None)
        hints.append(hint)
    axis = travel(seeds, runs, hints)
    inputs = input_gaps(seeds, runs)
    if not axis:
        return [], inputs, None
    # Prioritize ranges that no successful seed sampled at the boundary.
    sampled = observations(axis, seeds, runs)
    missing = [t for t, row in zip(axis["targets"], sampled) if row["nearest_edge_error"] != 0]
    primary = [case for case in _route_gaps(axis, paths) if case]
    spare = [case for case in _neighbors(dict(axis, targets=missing), paths) if case]
    return primary + inputs, spare, axis


def observations(axis, cases, runs):
    """Report measured distances at presses, never assume a projected trip succeeded."""
    if not axis:
        return []
    rows = []
    for target in axis["targets"]:
        action = target["action"]
        distances = []
        for case, run in zip(cases, runs):
            if not run.get("ok") or run.get("physics_fps") != axis["hz"]:
                continue
            presses = {math.floor(e["t"] * axis["hz"] + 0.5) for e in case["plan"]["timeline"]
                       if e["action"] == action and e["pressed"]}
            for row in run.get("probes", []):
                value = row["values"].get(axis["path"])
                if _number(value) and (not action or row["frame"] in presses):
                    distances.append(abs(value - target["center"]) - target["radius"])
        rows.append(dict(path=axis["path"], center=target["center"], radius=target["radius"], action=action,
                         nearest_edge_error=min(map(abs, distances), default=None),
                         inside=any(d < 0 for d in distances), outside=any(d > 0 for d in distances)))
    return rows
