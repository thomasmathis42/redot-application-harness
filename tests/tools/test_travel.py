"""Route inference from the same idle and single-input samples used by adapt."""
from copy import deepcopy
import math
from pathlib import Path
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from rah_scenarios import HELD, PRESS, generate  # noqa: E402
from rah_travel import travel  # noqa: E402

PATH = "Actor:distance"


def hint(center, radius=3, field="distance"):
    return dict(field=field, center=center, radius=radius, action="use")


def seeds(hz=60, origin=0, speeds=None, paths=(PATH,)):
    if speeds is None:
        speeds = {"east": 2, "west": 0}
    cases = [case for case in generate(list(speeds), list(paths)) if case["kind"] in ("idle", "single")]
    results = []
    for case in cases:
        step = speeds[case["actions"][0]] if case["actions"] else 0
        rows = []
        for t in HELD:
            frame = math.floor(t * hz + 0.5)
            value = origin + step * (frame - math.floor(PRESS * hz + 0.5))
            rows.append(dict(frame=frame, values=dict.fromkeys(paths, value)))
        results.append(dict(ok=True, physics_fps=hz, probes=rows))
    return cases, results


def test_blocked_reverse_and_rounded_sample_frames_preserve_inputs():
    cases, results = seeds(hz=37, origin=10, paths=("Actor:total_distance", PATH))
    hints = [hint(54), hint(55), hint(24, 4)]
    before = deepcopy((cases, results, hints))
    route = travel(cases, results, hints)
    assert route == dict(path=PATH, forward="east", reverse="west", hz=37, targets=[
        dict(hints[2], center_tick=7, edge_tick=5),
        dict(hints[0], center_tick=22, edge_tick=21),
        dict(hints[1], center_tick=23, edge_tick=21),
    ])
    assert (cases, results, hints) == before


def test_prefer_more_targets_in_decreasing_direction_and_bound_actual_center():
    cases, results = seeds(hz=10, origin=20, speeds={"move_right": 2, "move_left": -2})
    hints = [hint(24), hint(20), hint(4), hint(-100, 4), hint(-100.5), hint(19, 0)]
    assert travel(cases, results, hints) == dict(
        path=PATH, forward="move_left", reverse="move_right", hz=10, targets=[
            dict(hints[5], center_tick=1, edge_tick=1),
            dict(hints[2], center_tick=8, edge_tick=7),
            dict(hints[3], center_tick=60, edge_tick=58),
        ])


def test_select_path_by_coverage_but_reject_equal_support():
    cases, results = seeds(paths=("A:depth", "B:distance"))
    hints = [hint(20, field="depth"), hint(20)]
    assert travel(cases, results, hints) is None
    assert travel(cases, results, hints + [hint(40)])["path"] == "B:distance"


def test_fractional_step_and_unguarded_ranges():
    cases, results = seeds(origin=0.25, speeds={"up": 0, "down": 0.125})
    hints = [dict(hint(1.5, 0.25), action=None), hint(0.5, 1)]
    assert travel(cases, results, hints) == dict(
        path=PATH, forward="down", reverse="up", hz=60, targets=[
            dict(hints[1], center_tick=2, edge_tick=None),
            dict(hints[0], center_tick=10, edge_tick=8),
        ])


@pytest.mark.parametrize("speeds", [
    {"east": 2}, {"east": 2, "north": -2}, {"east": 0, "west": 0},
    {"east": 2, "west": 2}, {"east": 2, "west": -1}, {"east": 2, "west": -2, "up": 2, "down": 0},
])
def test_require_one_tested_consistent_axis(speeds):
    assert travel(*seeds(speeds=speeds), [hint(20)]) is None


@pytest.mark.parametrize("update", [
    {"ok": False}, {"ended_by": "exited"}, {"physics_fps": 30}, {"physics_fps": True},
    {"physics_fps": 1 << 4096}, {"probes": []}, {"probes": [{}]},
])
def test_an_unusable_reverse_is_not_a_blocked_reverse(update):
    cases, results = seeds()
    results[-1].update(update)
    assert travel(cases, results, [hint(20)]) is None


@pytest.mark.parametrize("run,sample,value", [
    (0, 1, 1), (1, 0, 1), (1, 2, 30), (2, 1, -10), (1, 2, None),
    (0, 0, False), (1, 1, math.nan), (2, 3, math.inf), (1, 3, 1 << 4096),
])
def test_require_stationary_idle_common_origin_and_steady_motion(run, sample, value):
    cases, results = seeds()
    results[run]["probes"][sample]["values"][PATH] = value
    assert travel(cases, results, [hint(20)]) is None


def test_ignore_unusable_or_unreachable_hints():
    hints = [hint(30, field="other"), hint(-20), hint(0), hint(30, -1), hint(20, True),
             hint(1 << 4096), hint(math.nan), hint(30, math.inf), hint(33, 0.1)]
    assert travel(*seeds(), hints) is None
