"""Turn repeated known-good rah_run results into plans with expect rules for rah_check.py."""

from __future__ import annotations

import copy
import json
import math

from rah_diagnose import MACHINE_PATH, MAX_TEXT, _clean, _difference, _number, _probes, diagnose
import rah_run
from rah_timeline import MAX_PROBES, MAX_TIMES, check_probes

MAX_PLANS = 32
MAX_RULES = 128
MAX_VALUES = 20000  # Encoded probe values the player allows in one run.
REDACTED = "<absolute path>"
# Warnings that still make a recording unfit as evidence.
UNFIT = {"early_exit", "truncated_probe", "non_finite_probe"}


def _tick(at, hz):
    return rah_run.player_frame(at, hz)


def _rows(run, label, probes, fps, duration):
    """Return the samples of one run by frame, or raise unless every scheduled one is trustworthy."""
    faults = sorted({f["kind"] for f in diagnose(run) if f["severity"] == "error" or f["kind"] in UNFIT})
    if faults:
        raise ValueError(f"{label} run is not trustworthy: " + ", ".join(faults))
    hz, frames, rows = run["physics_fps"], run["frames"], _probes(run)
    if run.get("fps") != fps or frames != max(1, math.ceil(rah_run.player_seconds(duration) * hz)):
        raise ValueError(f"{label} run does not match the plan's fps and duration")
    count = 0
    for i, probe in enumerate(probes):
        for frame in rah_run.probe_frames(probe, hz, frames):
            if frame not in rows or probe["path"] not in rows[frame]["values"]:
                raise ValueError(f"{label} run has no sample of probes[{i}] at frame {frame}")
            count += 1
    if count != sum(len(row["values"]) for row in rows.values()):
        raise ValueError(f"{label} run has samples that the plan did not request")
    for frame, row in rows.items():
        if REDACTED in json.dumps(row["values"], ensure_ascii=False):
            raise ValueError(f"{label} run has a redacted sample at frame {frame}")
    return rows


def _supported(value):
    """Accept scalars that an eq rule can hold. Text that looks like a local path is never copied."""
    if isinstance(value, str):
        return len(value) <= MAX_TEXT and not MACHINE_PATH.search(value)
    if _number(value):
        try:
            return math.isfinite(value)
        except OverflowError:
            return False
    return value is None or isinstance(value, bool)


def _size(value):
    """Count encoded values the way the player's budget does."""
    if isinstance(value, dict) and not isinstance(value.get("type"), str):
        value = list(value.values())
    return 1 + sum(map(_size, value)) if isinstance(value, list) else 1


def _times(probe, hz, frames, duration):
    """Return {frame: time} for the samples of a probe that a rule can address."""
    if "every" in probe:
        times = {frame: frame / hz for frame in rah_run.probe_frames(probe, hz, frames)}
    else:
        times = {}
        for at in probe.get("at", []):
            times.setdefault(_tick(at, hz), at)
        if len(probe.get("at", [])) < MAX_TIMES:
            times.setdefault(frames, duration)
    if times.get(frames, 0) > duration:
        times[frames] = duration
    # A duration between ticks can end on a frame that no permitted time rounds to.
    return {frame: at for frame, at in sorted(times.items()) if _tick(at, hz) == frame}


def _candidates(index, probe, times, first, second, tolerance):
    """Yield ((rank, changes, probe index, frame), frame) for one path, or nothing if it is unstable."""
    path = probe["path"]
    if any(_difference(row["values"][path], second[frame]["values"][path], tolerance)
           for frame, row in first.items() if path in row["values"]):
        return  # Agreement at other times could be chance.
    frames = [frame for frame in times if _supported(first[frame]["values"][path])]
    if not frames:
        return
    changes, before, last = [], None, frames[0]
    for previous, frame in zip(frames, frames[1:]):
        # Compare with the last change so that slow drift is noticed, and require it in both runs.
        if all(_difference(rows[last]["values"][path], rows[frame]["values"][path], tolerance)
               for rows in (first, second)):
            before = previous if before is None else before
            changes.append(frame)
            last = frame
    ranks = {}
    if changes:
        # The last change holds to the end. Check it there, where a later reversal also shows.
        changes[-1] = frames[-1]
        ranks = {changes[0]: 0}
        ranks.setdefault(frames[-1], 1)
        ranks.setdefault(before, 2)
        for i, frame in enumerate(changes[1:]):
            ranks.setdefault(frame, 4 + i)
    else:
        ranks[frames[-1]] = 3
    for frame, rank in ranks.items():
        yield (rank, len(changes), index, frame), frame


def _add_rules(plan, runs, tolerance):
    if not isinstance(plan, dict):
        raise ValueError("expected a plan object")
    if "expect" in plan:
        raise ValueError("plan already has expect rules")
    _, fps, duration = rah_run.prepare(plan)
    probes = plan.get("probes", [])
    check_probes(probes, duration)
    first, second = (_rows(run, label, probes, fps, duration) for run, label in zip(runs, ("first", "second")))
    if runs[0]["physics_fps"] != runs[1]["physics_fps"]:
        raise ValueError("runs have different physics rates")
    hz, frames = runs[0]["physics_fps"], runs[0]["frames"]
    times = [_times(probe, hz, frames, duration) for probe in probes]
    ranked = sorted(item for i, probe in enumerate(probes)
                    for item in _candidates(i, probe, times[i], first, second, tolerance))
    # The checker reads a repeating probe's rules through an extra probe, which also samples the last frame.
    slots = MAX_PROBES - len(probes)
    room = MAX_VALUES - max(sum(_size(value) for row in rows.values() for value in row["values"].values())
                            for rows in (first, second))
    added, chosen = set(), []
    for (_, _, index, _), frame in ranked:
        if len(chosen) == MAX_RULES:
            break
        if "every" in probes[index]:
            new = index not in added
            cost = int(frame != frames)
            if new:
                cost += max(_size(rows[frames]["values"][probes[index]["path"]]) for rows in (first, second))
            if new and not slots or cost > room:
                continue
            room -= cost
            slots -= new
            added.add(index)
        chosen.append((frame, index))
    if not chosen:
        raise ValueError("no stable, supported sample to use as evidence")
    result = copy.deepcopy(plan)
    result["expect"] = [{"at": times[index][frame], "path": probes[index]["path"], "op": "eq",
                         "value": first[frame]["values"][probes[index]["path"]]}
                        for frame, index in sorted(chosen)]
    # Import late: the checker may import this module.
    from rah_check import player_plan
    rah_run.prepare(player_plan(result)[0])
    return result


def generate_rules(plans: list[dict], first: list[dict], second: list[dict], tolerance: float = 1e-5) -> list[dict]:
    """Return a copy of every plan with 1 to 128 eq rules that both known-good runs satisfy.

    first and second hold one rah_run result per plan, from two separate executions.
    Check the plans with the same tolerance. Raise ValueError naming the plan if any
    recording is unreliable or incomplete, or offers no stable scalar value.
    """
    if not _number(tolerance) or not 0 <= tolerance < math.inf:
        raise ValueError("tolerance must be a finite, non-negative number")
    if not all(isinstance(rows, (list, tuple)) for rows in (plans, first, second)):
        raise ValueError("plans and both sets of results must be lists")
    if not 1 <= len(plans) <= MAX_PLANS or not len(plans) == len(first) == len(second):
        raise ValueError(f"expected 1 to {MAX_PLANS} plans with one result per plan in both sets")
    output = []
    for i, (plan, *runs) in enumerate(zip(plans, first, second)):
        try:
            output.append(_add_rules(plan, runs, tolerance))
        except ValueError as exc:
            raise ValueError(f"plan-{i}: {_clean(exc)}") from None
        except (TypeError, OverflowError, RecursionError):
            raise ValueError(f"plan-{i}: malformed plan or result") from None
    return output
