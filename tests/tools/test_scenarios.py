"""Generated input plans: validity, comparability, coverage and determinism."""
import math
from pathlib import Path
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_run as runner  # noqa: E402
from rah_scenarios import adapt, generate  # noqa: E402

UI = ["ui_accept", "ui_select", "ui_cancel", "ui_focus_next", "ui_left", "ui_right", "ui_up", "ui_down",
      "ui_text_caret_left", "ui_page_up"]
MOVES = ["move_left", "move_right", "move_up", "move_down"]
FULL = [*UI, *MOVES, "ability", "use", "pause", "quit"]
CATALOGS = [[], ["use"], ["pause"], UI, MOVES, FULL, [f"action_{i}" for i in range(64)]]


def held(case):
    """Return {action: [(press, release)]}, checking that every press is released."""
    down, spans, previous = {}, {}, 0
    for event in case["plan"]["timeline"]:
        assert event.keys() == {"t", "action", "pressed"} and event["t"] >= previous
        previous, action = event["t"], event["action"]
        assert (action not in down) == event["pressed"]
        if event["pressed"]:
            down[action] = event["t"]
        else:
            spans.setdefault(action, []).append((down.pop(action), event["t"]))
    assert not down
    return spans


def of(cases, kind):
    return [case["actions"] for case in cases if case["kind"] == kind]


@pytest.mark.parametrize("actions", CATALOGS)
@pytest.mark.parametrize("limit", [*range(1, 9), 16, 32])
def test_plans_run_offline_and_share_samples(actions, limit):
    paths = ["Actor:position:x", "Actor:position:y"]
    cases = generate(actions, paths, limit)
    assert 1 <= len(cases) <= limit and cases[0]["kind"] == "idle" and cases[0]["plan"]["timeline"] == []
    assert len({case["name"] for case in cases}) == len(cases)
    samples = cases[0]["plan"]["probes"][0]["at"]
    duration = cases[0]["plan"]["duration"]
    assert len(samples) <= 8 and samples[0] == 0 and samples[-1] == duration and samples == sorted(samples)
    singles = [actions[0] for actions in of(cases, "single")]
    for case in cases:
        assert case.keys() == {"name", "kind", "actions", "plan"}
        assert case["plan"].keys() == {"duration", "timeline", "probes"}
        assert case["plan"]["duration"] == duration
        assert case["plan"]["probes"] == [{"path": path, "at": samples} for path in paths]
        runner.prepare(case["plan"])
        spans = held(case)
        assert set(spans) == set(case["actions"]) <= set(actions)
        for rate in (10, 30, 60, 120):
            assert all(math.floor(event["t"] * rate + 0.5) < math.ceil(duration * rate)
                       for event in case["plan"]["timeline"])
        if case["kind"] == "pair":
            assert set(case["actions"]) <= set(singles)


def test_pair_matches_single_timing_with_early_and_late_samples():
    cases = generate(MOVES, ["Actor:position"])
    spans = {tuple(span) for case in cases if case["kind"] in ("single", "pair") for span in held(case).values()}
    ((start, end),), = spans
    samples = cases[0]["plan"]["probes"][0]["at"]
    assert start in samples and 0.4 in samples and end in samples and end - start >= 1
    assert start < 0.4 < end


def test_default_catalog_is_diverse_and_project_actions_come_first():
    cases = generate(FULL, ["Actor:position"])
    assert len(cases) == 16
    assert {case["kind"] for case in cases} == {"idle", "single", "pair", "sequence"}
    singles = [row[0] for row in of(cases, "single")]
    assert set(singles) == {*MOVES, "ability", "use", "pause"} and set(singles[:4]) == set(MOVES)
    assert len(of(cases, "pair")) == 4
    names = [case["name"].split(":")[0] for case in cases if case["kind"] == "sequence"]
    assert {"repeat", "pause", "overlap"} <= set(names)
    # A larger budget reaches the built-in actions, and quitting is excluded.
    singles = [row[0] for row in of(generate(FULL, [], 32), "single")]
    assert "ui_accept" in singles and "quit" not in singles


def test_small_limit_keeps_a_complete_pair_comparison():
    assert [case["kind"] for case in generate(MOVES, [], 4)] == ["idle", "single", "single", "pair"]
    assert [case["kind"] for case in generate(MOVES, [], 2)] == ["idle", "single"]


def test_every_non_exit_action_is_held_when_the_budget_allows():
    singles = of(generate([*FULL, "exit_game", "quitGame"], [], 32), "single")
    assert sorted(row[0] for row in singles) == sorted(set(FULL) - {"quit"})


@pytest.mark.parametrize("actions", [
    MOVES, UI, ["W", "A", "S", "D"], ["MoveLeft", "MoveRight", "MoveUp", "MoveDown"],
    ["moveleft", "moveright", "moveup", "movedown"], ["north", "south", "east", "west"],
    ["p1_left", "p1_right", "p1_up", "p1_down"], ["left_stick_left", "left_stick_right", "left_stick_up", "left_stick_down"],
    ["strafe_left", "strafe_right", "move_forward", "move_backward"]])
def test_common_direction_names_form_all_diagonals(actions):
    pairs = of(generate(actions, []), "pair")
    assert len(pairs) == 4 and len({frozenset(pair) for pair in pairs}) == 4
    first, second = map(set, pairs[:2])
    assert not first & second


@pytest.mark.parametrize("actions", [
    ["left", "right", "leap"], ["pick_up", "left_click", "right_click"], ["left", "right", "back"],
    ["p1_left", "p1_right", "p2_up", "p2_down"], ["ui_text_caret_left", "ui_text_caret_up"]])
def test_unrelated_names_are_not_diagonals(actions):
    assert of(generate(actions, [], 32), "pair") == []


def test_project_movement_outranks_view_controls_and_ui():
    actions = [*UI, "look_left", "look_right", "look_up", "look_down", *MOVES]
    cases = generate(actions, [])
    assert {name for pair in of(cases, "pair") for name in pair} == set(MOVES)


def test_pause_brackets_samples_and_uses_a_separate_resume():
    toggle = next(case for case in generate(["right", "pause"], ["Actor:x"]) if case["name"].startswith("pause:"))
    spans = held(toggle)
    assert len(spans["pause"]) == 2
    (paused, _), (resumed, _) = spans["pause"]
    assert sum(paused < t <= resumed for t in toggle["plan"]["probes"][0]["at"]) == 2
    assert spans["right"][0][0] < paused and spans["right"][0][1] > resumed
    separate = next(case for case in generate(["right", "pause", "resume"], []) if case["name"].startswith("pause:"))
    assert len(held(separate)["pause"]) == len(held(separate)["resume"]) == 1


def test_output_is_deterministic_deduplicated_and_independent():
    first = generate(FULL, ["A:x"])
    assert first == generate(list(FULL), ["A:x"]) == generate(FULL + FULL[:3], ["A:x", "A:x"])
    first[0]["plan"]["probes"][0]["at"].clear()
    assert first[1]["plan"]["probes"][0]["at"] and generate(FULL, ["A:x"])[0]["plan"]["probes"][0]["at"]


@pytest.mark.parametrize("args", [
    ("move", []), ([""], []), ([1], []), ([], [None]), ([], "path"), (["a"] * 65, []), ([], ["a"] * 65),
    ([], [], 0), ([], [], 33), ([], [], True), ([], [], 4.0)])
def test_invalid_input_is_refused(args):
    with pytest.raises(ValueError):
        generate(*args)


def test_catalog_and_limit_boundaries():
    cases = generate([f"action_{i}" for i in range(64)], [f"Node{i}:x" for i in range(64)], 32)
    assert len(cases) == 32 and all(len(case["plan"]["probes"]) == 64 for case in cases)
    assert [case["kind"] for case in generate(MOVES, [], 1)] == ["idle"]


# Adaptive cases run against a small synthetic world instead of the engine.

WORLD_ACTIONS = [*MOVES, "ability", "use", "pause"]
WORLD_PATHS = [".:count", "Body:position:x", "Body:position:y", "Body:moving", "Body:clock"]


def play(plan, items=((100, 0),), radius=30, wall=None, speed=200, fps=60, repeat=False, use_at=None, paths=()):
    """Move a body, count item entries and record the requested probes before each frame's input."""
    x = y = count = 0
    down, inside, used, rows = set(), set(), False, []
    at = {math.floor(t * fps + 0.5) for probe in plan["probes"] for t in probe["at"]}
    vectors = {"move_right": (1, 0), "move_left": (-1, 0), "move_up": (0, -1), "move_down": (0, 1)}
    for frame in range(math.ceil(plan["duration"] * fps) + 1):
        if frame in at:
            values = {".:count": count, "Body:position:x": x, "Body:position:y": y,
                      "Body:moving": any(name in vectors for name in down), "Body:clock": frame / fps}
            values.update(dict.fromkeys(paths, 0))
            rows.append({"frame": frame, "t": frame / fps,
                         "values": {probe["path"]: values[probe["path"]] for probe in plan["probes"]}})
        for event in plan["timeline"]:
            if math.floor(event["t"] * fps + 0.5) == frame:
                (down.add if event["pressed"] else down.discard)(event["action"])
                if event["action"] == "use" and event["pressed"] and use_at and abs(x - use_at) < 30 and not used:
                    used, count = True, count + 100
        x += sum(vectors[name][0] for name in down if name in vectors) * speed / fps
        y += sum(vectors[name][1] for name in down if name in vectors) * speed / fps
        if wall is not None:
            x = min(x, wall)
        near = {i for i, item in enumerate(items) if math.dist((x, y), item) < radius}
        count += len(near - inside)
        inside = near if repeat else inside | near
    return {"ok": True, "physics_fps": fps, "ended_by": "duration", "probes": rows}


def explore(limit=16, actions=WORLD_ACTIONS, paths=WORLD_PATHS, **world):
    seeds = [case for case in generate(actions, paths) if case["kind"] in ("idle", "single")]
    seeds.append(next(case for case in generate(actions, paths) if case["kind"] == "pair"))
    return seeds, adapt(seeds, [play(case["plan"], **world) for case in seeds], limit)


def reveals(cases, good, bad):
    return [case["name"] for case in cases
            if play(case["plan"], **good)["probes"] != play(case["plan"], **bad)["probes"]]


def test_adapted_cases_are_valid_bounded_and_deterministic():
    seeds, extra = explore(32, wall=150)
    assert 16 <= len(extra) <= 32 and explore(32, wall=150)[1] == extra
    assert explore(5, wall=150)[1] == extra[:5] and explore(0)[1] == []
    names = [case["name"] for case in seeds + extra]
    lines = [case["plan"]["timeline"] for case in seeds + extra]
    assert len(set(names)) == len(names) and all(line not in lines[:i] for i, line in enumerate(lines))
    for case in extra:
        assert case.keys() == {"name", "kind", "actions", "plan"} and case["kind"] == "sequence"
        assert [probe["path"] for probe in case["plan"]["probes"]] == WORLD_PATHS
        samples = case["plan"]["probes"][0]["at"]
        assert set(seeds[0]["plan"]["probes"][0]["at"]) <= set(samples)
        assert samples == sorted(set(samples)) and samples[-1] == case["plan"]["duration"] <= 4
        assert set(held(case)) == set(case["actions"]) <= set(WORLD_ACTIONS) - {"pause"}
        assert case["plan"]["timeline"][-1]["t"] < case["plan"]["duration"]
        runner.prepare(case["plan"])


def test_adapt_leaves_its_input_and_later_generated_cases_alone():
    before = generate(WORLD_ACTIONS, WORLD_PATHS)
    seeds, extra = explore()
    assert all(case in before for case in seeds) and generate(WORLD_ACTIONS, WORLD_PATHS) == before
    extra[0]["plan"]["probes"][0]["at"].clear()
    assert extra[0]["plan"]["probes"][1]["at"] and extra[1]["plan"]["probes"][0]["at"]


@pytest.mark.parametrize("good,bad", [
    (dict(radius=25), dict(radius=45)), (dict(radius=40), dict(radius=25)), (dict(repeat=False), dict(repeat=True)),
    (dict(items=((-100, 0),), radius=25), dict(items=((-100, 0),), radius=45)),
    (dict(use_at=150, wall=150), dict(use_at=None, wall=150)), (dict(use_at=100), dict(use_at=None)),
    (dict(items=((450, 0),)), dict(items=())), (dict(items=((240, -200),)), dict(items=()))],
    ids=["wider", "narrower", "repeats", "left", "use_at_wall", "use_midway", "far", "corner"])
def test_adapted_cases_reveal_state_the_seeds_miss(good, bad):
    seeds, extra = explore(**good)
    # Entry times differ slightly with a new radius, but the sampled seeds agree.
    assert not reveals(seeds, good, bad)
    assert reveals(extra, good, bad)


def test_boundary_return_and_interaction_all_fit_in_a_small_budget():
    seeds, extra = explore(5)
    assert [case["name"].split("@")[0] for case in extra] == ["offset", "sweep", "again", "far", "visit"]
    offset = held(extra[0])
    (side, ((_, turn),)), (route, ((start, end),)) = offset.items()
    assert (side, route) == ("move_up", "move_right") and turn == start and end - start >= 1
    # A visit stops at the first sample showing the change, then interacts.
    visit = held(next(case for case in extra if case["name"].startswith("visit")))
    assert visit["move_right"] == [(0.2, 0.8)] and min(visit.get("use", visit.get("ability")))[0] > 0.8


def test_shared_flags_and_clocks_are_not_events():
    names = {case["name"].split("@")[0] for case in explore(32, items=())[1]}
    assert names == {"sweep", "far", "corner"}


@pytest.mark.parametrize("actions,limit", [(["use"], 5), (["jump", "use"], 8)])
def test_return_and_approach_use_the_same_interaction_after_a_pickup(actions, limit):
    _, extra = explore(limit, actions=[*MOVES, *actions], items=((190, 0),))
    # Stop after returning to the origin, or after approaching the item.
    # Both routes must have collected it before testing reach.
    for x, expected in [(0, 1), (200, 101)]:
        matches = []
        for case in extra:
            spans = held(case)
            if "use" not in spans or "move_right" not in spans:
                continue
            rows = play(case["plan"], items=((190, 0),), use_at=200)["probes"]
            if abs(rows[-1]["values"]["Body:position:x"] - x) < 1:
                matches.append(rows[-1]["values"][".:count"])
        assert expected in matches


def test_interaction_retries_blocked_direction_after_a_state_change():
    # The upper route changes inventory. Moving right normally hits a wall.
    _, extra = explore(5, actions=[*MOVES, "jump", "use"], items=((0, -190),), wall=65)
    far, near = [case for case in extra if case["name"].startswith(("return_use@", "approach_use@"))]
    for case in far, near:
        spans = held(case)
        assert spans["move_up"] == [(0.2, 1.2)] and spans["move_down"] == [(1.2, 2.2)]
        assert len(spans["use"]) == 1 and spans["use"][0][0] > 2.2
        runner.prepare(case["plan"])
    assert "move_right" not in held(far)
    assert held(near)["move_right"][0][1] < held(near)["use"][0][0]
    # An unlocked crossing permits the interaction on the far side of the
    # original wall. Ignoring distance would also accept the earlier tap.
    for case, expected in [(far, 1), (near, 101)]:
        trace = play(case["plan"], items=((0, -190),), use_at=160)
        assert trace["probes"][-1]["values"][".:count"] == expected


def test_restart_follows_observed_expiry_and_samples_both_sides():
    paths = [*WORLD_PATHS, ".:spawn_timer", ".:time_left"]
    cases = generate([*MOVES, "use", "retry"], paths)
    runs = [play(case["plan"], paths=paths[-2:]) for case in cases]
    for run in runs:
        for row in run["probes"]:
            row["values"][".:spawn_timer"] = 4 - row["t"]
            row["values"][".:time_left"] = 13.5 - row["t"]
    extra = adapt(cases, runs, 5)
    retry, = [case for case in extra if "retry" in case["actions"]]
    spans = held(retry)
    start, end = spans["retry"][0]
    assert 13.5 < start < 14.5 and spans["use"][0][0] < 13.5
    assert spans["move_right"][0][1] < spans["use"][0][0]
    assert spans["use"][0][1] < spans["move_right"][1][0] < start
    plan = retry["plan"]
    runner.prepare(plan)
    times = plan["probes"][0]["at"]
    assert times == sorted(set(times)) and len(times) <= 32
    assert any(13.5 < t <= start for t in times) and times[-1] == plan["duration"] > end
    assert adapt(cases, runs, 2) == extra[:2]
    failed = [dict(run, ok=False) if case["name"] == "single:retry" else run
              for case, run in zip(cases, runs)]
    assert all("retry" not in case["actions"] for case in adapt(cases, failed, 32))
    for row in runs[0]["probes"]:
        row["values"][".:time_left"] = 13.5
        row["values"][".:spawn_timer"] = 4
    assert all("retry" not in case["actions"] for case in adapt(cases, runs, 32))


def test_crowded_catalog_keeps_restart_and_movement_seeds():
    actions = [*MOVES, "jump", "dash", "attack", "use", "retry"]
    cases = generate(actions, WORLD_PATHS)
    assert len(cases) == 16
    assert {a for a, in of(cases, "single")} == set(actions)


@pytest.mark.parametrize("seconds,expected", [(12, 1), (60, 0)])
def test_restart_without_movement_is_bounded(seconds, expected):
    cases = generate(["restart"], [".:timer"])
    runs = [play(case["plan"], paths=[".:timer"]) for case in cases]
    for row in runs[0]["probes"]:
        row["values"][".:timer"] = seconds - row["t"]
    extra = adapt(cases, runs, 1)
    assert len(extra) == expected
    if expected:
        assert held(extra[0]) == {"restart": [(12.4, 12.5)]}
        runner.prepare(extra[0]["plan"])


def test_restart_that_moves_the_player_is_not_a_direction():
    actions = [*MOVES, "restart"]
    cases = generate(actions, WORLD_PATHS)
    movement = next(case["plan"] for case in cases if case["name"] == "single:move_left")
    runs = [play(movement if case["name"] == "single:restart" else case["plan"]) for case in cases]
    assert all("restart" not in case["actions"] for case in adapt(cases, runs, 32))


def test_only_successful_observations_are_used():
    cases = generate(WORLD_ACTIONS, WORLD_PATHS)
    results = [play(case["plan"]) for case in cases]
    failed = {"ok": False, "error": {"code": "timeout", "message": ""}}
    assert adapt(cases, [failed] * len(cases), 8) == adapt([], [], 8) == []
    assert adapt(cases, [failed, *results[1:]], 8) == []
    index = [case["name"] for case in cases].index("single:use")
    for bad in (failed, dict(results[index], ended_by="exited"), dict(results[index], probes=[])):
        extra = adapt(cases, [*results[:index], bad, *results[index + 1:]], 32)
        assert extra and all("use" not in case["actions"] for case in extra)


def test_no_mover_gives_no_cases():
    assert explore(speed=0)[1] == []
    assert explore(paths=[".:count"])[1] == []


def test_controls_are_never_repeated_as_interactions():
    actions = ["right", "open_menu", "resume", "unpause", "quit", "jump"]
    cases = [{"name": name, "kind": "single", "actions": [name],
              "plan": dict(generate(["right"], ["A:position:x"])[1]["plan"])} for name in actions]
    idle = generate([], ["A:position:x"])[0]
    trace = [{"frame": frame, "values": {"A:position:x": 0}} for frame in (12, 24, 48, 72)]
    still = {"ok": True, "physics_fps": 60, "probes": trace}
    moved = dict(still, probes=[{"frame": row["frame"], "values": {"A:position:x": row["frame"] - 12}}
                                for row in trace])
    extra = adapt([idle, *cases], [still, moved, *[still] * 5], 32)
    assert {name for case in extra for name in case["actions"]} == {"right", "jump"}


def test_probes_dropped_from_a_seed_stay_dropped_for_its_actions():
    cases = generate(WORLD_ACTIONS, [*WORLD_PATHS, "Item:x"])
    for case in cases:
        if case["name"] == "single:move_right":
            case["plan"] = dict(case["plan"], probes=case["plan"]["probes"][:-1])
    extra = adapt(cases, [play(case["plan"], paths=["Item:x"]) for case in cases], 16)
    kept = {("move_right" in case["actions"], len(case["plan"]["probes"])) for case in extra}
    assert kept == {(True, 5), (False, 6)}


def test_other_tick_rates_and_action_names_work():
    actions = ["east", "west", "north", "south", "grab"]
    names = dict(zip(actions, MOVES[1:2] + MOVES[:1] + MOVES[2:] + ["use"]))
    cases = generate(actions, WORLD_PATHS)
    results = []
    for case in cases:
        line = [dict(event, action=names[event["action"]]) for event in case["plan"]["timeline"]]
        results.append(play(dict(case["plan"], timeline=line), fps=30))
    extra = adapt(cases, results, 8)
    assert len(extra) == 8 and extra[0]["name"].startswith("offset@") and extra[0]["actions"] == ["north", "east"]


@pytest.mark.parametrize("args", [([], [], -1), ([], [], 33), ([], [], True), ([], [], 1.0), ([], [{}], 1)])
def test_invalid_adapt_input_is_refused(args):
    with pytest.raises(ValueError):
        adapt(*args)
