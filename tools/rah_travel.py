"""Infer short, constant-speed routes to interaction ranges from seed probes."""

from __future__ import annotations

import math

import rah_scenarios as scenarios


def _number(value):
    # Keep differences within the exact integer range of a double before dividing.
    return type(value) in (int, float) and -(1 << 52) < value < 1 << 52


def _samples(case, result):
    if not isinstance(result, dict) or result.get("ok") is not True:
        return None
    hz = result.get("physics_fps")
    rows = result.get("probes")
    if type(hz) is not int or not 1 <= hz <= 1000 or not isinstance(rows, list):
        return None
    frames = set()
    for row in rows:
        if (not isinstance(row, dict) or type(row.get("frame")) is not int or not 0 <= row["frame"] < 1 << 63
                or row["frame"] in frames or not isinstance(row.get("values"), dict)):
            return None
        frames.add(row["frame"])
    return scenarios._held_values(case, result)


def _displacement(samples, path, origin, ticks):
    """Check the common origin and linear motion at every intervening frame sampled."""
    values = [samples[t].get(path) for t in scenarios.HELD]
    if not all(map(_number, values)):
        return None
    distance = values[-1] - origin
    if abs(distance) <= scenarios.CHANGE:
        distance = 0
    if all(abs((value - origin) - distance * tick / ticks[-1]) <= scenarios.CHANGE
           for value, tick in zip(values, ticks)):
        return distance
    return None


def _targets(hints, origin, distance, ticks, hz):
    targets = []
    for hint in hints:
        center, radius = hint.get("center"), hint.get("radius")
        if not _number(center) or not _number(radius) or radius < 0:
            continue
        # Scale by the measured interval before division to preserve integer edges.
        delta = center - origin
        at = delta * ticks / distance
        if not 0 < at <= 6 * hz:
            continue
        nearest = math.floor(at + 0.5)
        edge = (abs(delta) - radius) * ticks / abs(distance)
        if not nearest or (radius and abs(at - nearest) > radius * ticks / abs(distance) + 1e-3):
            continue  # A single tick can skip the entire range.
        # Try the first tick inside a fractional range. Allow for drift from
        # float32 motion when the boundary falls on an integral tick.
        first = math.ceil(edge - 1e-3) if edge >= -1e-3 else None
        targets.append(dict(hint, center_tick=nearest, edge_tick=first))
    return sorted(targets, key=lambda target: target["center_tick"])


def travel(cases: list[dict], results: list[dict], hints: list[dict]) -> dict | None:
    """Choose the tested axis and probe path that reach the most hinted ranges."""
    if not hints or len(cases) != len(results):
        return None
    idle, singles = None, {}
    for case, result in zip(cases, results):
        if case["kind"] not in ("idle", "single"):
            continue
        samples = _samples(case, result)
        if not samples:
            continue
        if case["kind"] == "idle":
            if idle:
                return None
            idle, hz = samples, result["physics_fps"]
        elif len(case["actions"]) == 1:
            action = case["actions"][0]
            if action in singles:
                return None
            singles[action] = (samples, result["physics_fps"])
    if not idle:
        return None

    frames = [math.floor(t * hz + 0.5) for t in scenarios.HELD]
    if len(set(frames)) != len(frames):
        return None
    ticks = [frame - frames[0] for frame in frames]
    moves = {name: samples for name, (samples, rate) in singles.items() if rate == hz}
    groups = scenarios._direction_sets(moves)
    best, tied = None, False
    for path, origin in idle[scenarios.PRESS].items():
        if not isinstance(path, str) or not _number(origin):
            continue
        leaf = path.rsplit(":", 1)[-1]
        matching = [hint for hint in hints if isinstance(hint, dict) and hint.get("field") == leaf]
        if not matching or _displacement(idle, path, origin, ticks) != 0:
            continue
        distances = {name: _displacement(samples, path, origin, ticks) for name, samples in moves.items()}
        for group in groups:
            for direction, forward in group.items():
                reverse = group.get(scenarios.OPPOSITE[direction])
                distance, back = distances[forward], distances.get(reverse)
                if not distance or back is None or (back and abs(distance + back) > scenarios.CHANGE):
                    continue
                targets = _targets(matching, origin, distance, ticks[-1], hz)
                if not targets:
                    continue
                if not best or len(targets) > len(best["targets"]):
                    best = dict(path=path, forward=forward, reverse=reverse, hz=hz, targets=targets)
                    tied = False
                elif len(targets) == len(best["targets"]):
                    # Either end of one measured axis is usable. Distinct axes or
                    # paths with equal support leave the intended motion ambiguous.
                    if path != best["path"] or forward != best["reverse"]:
                        tied = True
    return None if tied else best
