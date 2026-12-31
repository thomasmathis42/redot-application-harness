"""Generate a small, deterministic set of comparable input plans for rah_run.py.

Every generated case shares one duration and one set of sample times. Values can therefore
be compared frame by frame between cases, and idle is the baseline for all of them.
Adapted cases follow up on what those runs showed, on a denser and longer schedule.
"""

from __future__ import annotations

import math
import re

MAX_CATALOG = 64
MAX_CASES = 32
DURATION = 2.0
# Samples precede the inputs of their own frame: PRESS is the settled baseline and
# RELEASE is the last held frame.
PRESS, RELEASE = 0.2, 1.2
SAMPLES = (0.0, PRESS, 0.4, 0.8, RELEASE, 1.6, DURATION)

VERBS = ("move", "movement", "walk", "run", "go", "strafe")
DIRECTIONS = {"right": "right", "east": "right", "left": "left", "west": "left",
              "up": "up", "north": "up", "down": "down", "south": "down",
              "forward": "forward", "forwards": "forward",
              "back": "back", "backward": "back", "backwards": "back"}
OPPOSITE = {"right": "left", "left": "right", "up": "down", "down": "up", "forward": "back", "back": "forward"}
VIEW = {"look", "aim", "camera", "cam", "view", "turn", "rotate", "pan", "tilt"}
UI_DIRECTIONS = ("ui_right", "ui_up", "ui_left", "ui_down")
RESTART_WORDS = {"restart", "retry", "replay"}


def _tokens(name):
    """Split snake, kebab, camel and verb-prefixed names into lower-case words."""
    words = []
    for word in re.findall(r"[A-Z]+(?![a-z])|[A-Z]?[a-z]+|\d+", name):
        word = word.lower()
        verb = next((v for v in VERBS if word.startswith(v) and word[len(v):] in DIRECTIONS), "")
        words += [verb, word[len(verb):]] if verb else [word]
    return words


def _direction_sets(actions):
    """Return {direction: action} sets, most likely movement controls first."""
    wasd = {"w": "up", "a": "left", "s": "down", "d": "right"}
    if not wasd.keys() <= {name.lower() for name in actions}:
        wasd = {}
    groups = {}
    for name in actions:
        if name.startswith("ui_") and name not in UI_DIRECTIONS:
            continue
        words = _tokens(name)
        # The last direction wins, so left_stick_up means up.
        index = next((i for i in reversed(range(len(words))) if words[i] in DIRECTIONS), None)
        if index is not None:
            direction = DIRECTIONS[words.pop(index)]
        elif name.lower() in wasd:
            direction, words = wasd[name.lower()], []
        else:
            continue
        key = tuple(word for word in words if word not in VERBS)
        groups.setdefault(key, {}).setdefault(direction, name)
    ranked = []
    for key, found in groups.items():
        # A lone "back" is usually a menu action. Forward/back outranks up/down for diagonals.
        axes = ("forward", "back") if "forward" in found else ("up", "down")
        order = ("right", axes[0], "left", axes[1])
        found = {direction: found[direction] for direction in order if direction in found}
        both = any(d in found for d in ("right", "left")) and any(d in found for d in axes)
        player = all(word in ("p", "player") or word.isdigit() for word in key)
        if not found or not (both or player or key == ("ui",)):
            continue  # Names such as pick_up and left_click are ordinary actions.
        rank = 2 if key == ("ui",) else 3 if VIEW & set(key) else 0 if player else 1
        ranked.append((rank, found))
    return [found for _, found in sorted(ranked, key=lambda item: item[0])]


def _diagonals(found):
    axes = ("forward", "back") if "forward" in found else ("up", "down")
    # The first two together cover all four directions.
    corners = (("right", axes[0]), ("left", axes[1]), ("left", axes[0]), ("right", axes[1]))
    return [("pair", "pair", [found[a], found[b]], [(found[a], PRESS, RELEASE), (found[b], PRESS, RELEASE)])
            for a, b in corners if a in found and b in found]


def _single(action):
    return "single", "single", [action], [(action, PRESS, RELEASE)]


def _sequences(directions, others, pauses, resume):
    """Interleave repeat, pause and overlap cases, so any short prefix is varied."""
    moves = list(directions.values())
    move = moves[0] if moves else None
    rows = []

    def add(name, actions, holds):
        rows.append(("sequence", name, actions, holds))

    def repeat(action):
        # One tap precedes each of the 0.4, 0.8 and 1.2 second samples.
        add("repeat", [action], [(action, 0.2, 0.3), (action, 0.6, 0.7), (action, 1.0, 1.1)])

    def pause(action):
        # Paused at both the 0.8 and 1.2 samples. Movement continues before 1.6.
        held = move or next((name for name in others if name != action), None)
        again = resume or action
        holds = [(held, PRESS, 1.6)] if held else []
        add("pause", list(dict.fromkeys([held, action, again] if held else [action, again])),
            holds + [(action, 0.6, 0.7), (again, RELEASE, 1.3)])

    def overlap(action):
        # Matches the single movement case until the 0.4 second sample.
        add("overlap", [move, action], [(move, PRESS, RELEASE), (action, 0.4, 0.8)])

    if others or move:
        repeat(others[0] if others else move)
    if pauses and not pauses[0].startswith("ui_"):
        pause(pauses[0])
    if move and others:
        overlap(others[0])
        # Match the pause control exactly, apart from one tap entirely inside the pause.
        if pauses and "pause" in _tokens(pauses[0]):
            control = next(row for row in rows if row[1] == "pause")
            add("paused_input", [*control[2], others[0]], [*control[3], (others[0], 0.9, 1.0)])
    other_way = directions.get(OPPOSITE[next(iter(directions))]) if move else None
    if other_way:
        # Equal time each way, so a symmetric mover is back at its start by 1.6.
        add("reverse", [move, other_way], [(move, PRESS, 0.8), (other_way, 0.8, 1.4)])
        overlap(other_way)
    for action in others[1:]:
        if move:
            overlap(action)
        repeat(action)
    if move and others:
        repeat(move)
    if pauses and pauses[0].startswith("ui_"):
        pause(pauses[0])
    return rows


def _case(kind, name, actions, holds, paths, duration=DURATION, samples=SAMPLES):
    # Releases sort before presses on the same frame, so a repeated action stays valid.
    events = sorted((t, pressed, order, action) for order, (action, start, end) in enumerate(holds)
                    for t, pressed in ((start, True), (end, False)))
    return {"name": name + (":" + "+".join(actions) if actions else ""), "kind": kind, "actions": list(actions),
            "plan": {"duration": duration,
                     "timeline": [{"t": t, "action": action, "pressed": pressed} for t, pressed, _, action in events],
                     "probes": [{"path": path, "at": list(samples)} for path in paths]}}


def _catalog(values, label):
    if not isinstance(values, (list, tuple)) or len(values) > MAX_CATALOG:
        raise ValueError(f"{label} must be a list of at most {MAX_CATALOG} names")
    if any(not isinstance(value, str) or not value for value in values):
        raise ValueError(f"{label} must contain nonempty strings")
    return list(dict.fromkeys(values))


def generate(actions: list[str], paths: list[str], limit: int = 16) -> list[dict]:
    """Return up to limit cases of {name, kind, actions, plan}, most useful first.

    Catalog order breaks ties, so the same catalog always gives the same cases.
    A pair is only generated alongside the two single cases it is compared with.
    """
    actions, paths = _catalog(actions, "actions"), _catalog(paths, "paths")
    if type(limit) is not int or not 1 <= limit <= MAX_CASES:
        raise ValueError(f"limit must be an integer from 1 to {MAX_CASES}")

    # A successful exit cannot be distinguished from an unexpected early quit.
    actions = [a for a in actions if not {"quit", "exit"}.intersection(_tokens(a))]
    sets = _direction_sets(actions)
    primary = sets[0] if sets else {}
    words = {name: set(_tokens(name)) for name in actions}
    ui = [name for name in actions if name.startswith("ui_")]
    custom = [name for name in actions if name not in ui]
    directional = {name for found in sets for name in found.values()}

    resume = next((name for name in custom if words[name] & {"resume", "unpause"}), None)
    pauses = [name for name in custom if any(word.startswith("pause") for word in words[name]) and name != resume]
    pauses = pauses or [name for name in custom if words[name] & {"menu", "escape", "esc"}]
    controls = {*directional, *pauses, resume}
    others = [name for name in custom if name not in controls]
    if "ui_accept" in ui and (not others or set(primary.values()) & set(ui)):
        others.append("ui_accept")
    if not pauses and "ui_cancel" in ui:
        pauses = ["ui_cancel"]

    # Built-in UI actions only fill space left by the project's own controls.
    main = [*primary.values(), *others]
    main += [name for name in custom if name in directional and name not in main]
    main += [name for name in custom if name not in main]
    spare = [name for name in ("ui_accept", "ui_select", "ui_cancel", *UI_DIRECTIONS) if name in ui]
    spare = [name for name in dict.fromkeys([*spare, *ui]) if name not in main]

    pairs = [row for found in sets for row in _diagonals(found)]
    sequences = _sequences(primary, others, pauses, resume)

    room = limit - 1
    pair_quota, sequence_quota = min(len(pairs), (room + 1) // 4), min(len(sequences), room // 4)
    singles = main[:room - pair_quota - sequence_quota]
    # Keep a restart control in crowded catalogs without costing a movement input.
    restart = next((a for a in others if words[a] & RESTART_WORDS and not words[a] & VIEW), None)
    if restart and restart not in singles and len(singles) > len(primary) and sequence_quota:
        singles.append(restart)
        sequence_quota -= 1
    pairs = [row for row in pairs if set(row[2]) <= set(singles)]
    pairs = pairs[:room - len(singles) - sequence_quota]
    sequences = sequences[:room - len(singles) - len(pairs)]
    left = room - len(singles) - len(pairs) - len(sequences)
    singles += [name for name in [*main, *spare] if name not in singles][:left]

    rows = [("idle", "idle", [], []), *map(_single, singles), *pairs, *sequences]
    return [_case(*row, paths) for row in rows]


# Adaptive movement cases take at most four seconds. Only a restart waits for a clock.
HELD = tuple(t for t in SAMPLES if PRESS <= t <= RELEASE)
CHANGE = 1e-3  # Smaller numeric differences are treated as noise.
MAX_EVENTS = 4
CONTROL_WORDS = {"resume", "unpause", "menu", "escape", "esc", "quit", "exit"}
CLOCK_WORDS = {"time", "seconds", "timer", "countdown", "remaining", "clock", "timeleft"}


def _number(value):
    return type(value) in (int, float) and math.isfinite(value)


def _differs(a, b):
    return abs(a - b) > CHANGE if _number(a) and _number(b) else a != b


def _held_values(case, result):
    """Return {time: values} from the press to the last held frame, or None if unusable."""
    if not result.get("ok") or result.get("ended_by") == "exited" or not result.get("physics_fps"):
        return None
    rows = {row["frame"]: row["values"] for row in result.get("probes", [])}
    frames = [math.floor(t * result["physics_fps"] + 0.5) for t in HELD]
    return {t: rows[frame] for t, frame in zip(HELD, frames)} if all(f in rows for f in frames) else None


def _track(values, idle, node):
    """Return a node's displacement caused by the input at each held sample, or None."""
    axes = [path for path in (f"{node}:position:{axis}" for axis in "xyz") if path in idle[PRESS]]
    if not all(_number(row[t].get(path)) for path in axes for row in (values, idle) for t in HELD):
        return None
    track = [[values[t][path] - idle[t][path] for path in axes] for t in HELD]
    return None if math.hypot(*track[0]) > CHANGE else track


def _heading(track):
    """Return the unit vector of the first movement, or None for a node that stayed put."""
    for offset in track or ():
        length = math.hypot(*offset)
        if length > CHANGE:
            return [value / length for value in offset]
    return None


def _cosine(a, b):
    return sum(x * y for x, y in zip(a, b))


def _speeds(track):
    """Return the velocity over each interval between held samples."""
    return [[(b - a) / (end - start) for a, b in zip(track[i], track[i + 1])]
            for i, (start, end) in enumerate(zip(HELD, HELD[1:]))]


def _interrupted(track):
    """Return the sample by which a moving node stopped, slowed sharply or turned back."""
    speeds = _speeds(track)
    for i, (before, after) in enumerate(zip(speeds, speeds[1:])):
        fast, slow = math.hypot(*before), math.hypot(*after)
        if fast > CHANGE and (slow < fast / 2 or _cosine(before, after) < 0):
            return HELD[i + 2]
    return None


def _onsets(values, idle, ignored):
    """Return {path: first held sample at which it departs from idle}."""
    onsets = {}
    for path in idle[PRESS]:
        if path in ignored:
            continue
        changed = [path in values[t] and path in idle[t] and _differs(values[t][path], idle[t][path]) for t in HELD]
        if any(changed) and not changed[0]:  # A difference before the input is not its effect.
            onsets[path] = HELD[changed.index(True)]
    return onsets


def _expiry(idle):
    """Prefer a round clock over a shorter cooldown. Check every held sample."""
    clocks = []
    for path, value in idle[PRESS].items():
        if not _number(value) or not CLOCK_WORDS.intersection(_tokens(path.split(":")[-1])):
            continue
        end = value + PRESS
        if 2 < end <= 30 + CHANGE and all(_number(idle[t].get(path)) and abs(idle[t][path] + t - end) < 0.05
                                        for t in HELD):
            clocks.append(round(end, 1))
    return max(clocks, default=None)


def adapt(cases: list[dict], results: list[dict], limit: int) -> list[dict]:
    """Return up to limit further cases that follow up on successful generated runs.

    A node that responds to held inputs is taken as the mover. Each place where it is
    interrupted, or where some other value starts to differ from idle, is approached again
    with a sideways offset, an interaction, a return trip and a visit to a second place.
    Directions without such an event are explored further. Only actions with a successful
    run of their own are used. A short countdown also allows a post-expiry restart.
    """
    if type(limit) is not int or not 0 <= limit <= MAX_CASES:
        raise ValueError(f"limit must be an integer from 0 to {MAX_CASES}")
    if len(cases) != len(results):
        raise ValueError("expected one result per case")

    idle, seeds = None, []
    for case, result in zip(cases, results):
        values = _held_values(case, result) if case["kind"] in ("idle", "single", "pair") else None
        if values and case["kind"] == "idle":
            idle = idle or values
        elif values:
            seeds.append((tuple(case["actions"]), values, [probe["path"] for probe in case["plan"]["probes"]]))
    if not idle or not limit:
        return []
    alone = [actions[0] for actions, *_ in seeds if len(actions) == 1]
    seeds = [seed for seed in seeds if set(seed[0]) <= set(alone)]
    restart = next((name for name in alone if RESTART_WORDS.intersection(_tokens(name))
                    and not VIEW.intersection(_tokens(name))), None)
    expiry = _expiry(idle) if restart else None

    # The mover answers to the most inputs, then moves furthest by the first held sample.
    def response(node):
        moved = [track for actions, values, _ in seeds if len(actions) == 1
                 for track in [_track(values, idle, node)] if _heading(track)]
        return len(moved), sum(math.hypot(*track[1]) for track in moved)

    nodes = [path.removesuffix(":position:x") for path in idle[PRESS] if path.endswith(":position:x")]
    mover = max(nodes, key=response, default=None)
    if not expiry and (mover is None or not response(mover)[0]):
        return []
    tracks = {actions: _track(values, idle, mover) for actions, values, _ in seeds}
    headings = {actions: _heading(track) for actions, track in tracks.items() if _heading(track)}

    # Directions steer. Jumps and dashes also move, but remain usable as interactions.
    named = {}
    for found in _direction_sets(alone):
        for direction, name in found.items():
            named.setdefault(name, (direction, found))
    movers = [name for name in alone if (name,) in headings and not RESTART_WORDS.intersection(_tokens(name))]

    def opposite(name):
        facing = [other for other in movers if _cosine(headings[name,], headings[other,]) < -0.9]
        direction, found = named.get(name, ("", {}))
        by_name = found.get(OPPOSITE.get(direction))
        return by_name if by_name and (by_name in facing or by_name not in movers) else next(iter(facing), None)

    steers = [name for name in movers if name in named or opposite(name)] or movers
    movers = [*steers, *(name for name in movers if name not in steers)]
    taps = [name for name in alone if name not in named and name not in steers
            and (name == "ui_accept" or not name.startswith("ui_"))
            and not any(word.startswith("pause") or word in CONTROL_WORDS or word in RESTART_WORDS
                        for word in _tokens(name))]
    onsets = {actions: _onsets(values, idle, {f"{mover}:position:{axis}" for axis in "xyz"})
              for actions, values, _ in seeds}
    # An action that did nothing at the start may need a place to work.
    taps.sort(key=lambda name: bool(onsets[name,]) or name in movers)

    # Merge simultaneous changes. Ignore immediate ones shared by unrelated inputs, such as a moving flag.
    ranked = {}
    routes = [actions for actions in headings if set(actions) <= set(steers)]
    for route in routes:
        found = [(0, _interrupted(tracks[route]))]
        for path, at in onsets[route].items():
            shared = any(other.get(path) == at for actions, other in onsets.items() if not set(actions) & set(route))
            immediate = at == HELD[1]
            if not (shared and immediate):
                found.append((shared or immediate, at))
        for rank, at in found:
            if at is not None:
                ranked[route, at] = min(rank, ranked.get((route, at), rank))
    order = sorted(ranked, key=lambda event: (ranked[event], len(event[0]), routes.index(event[0]), event[1]))
    # Vary the route before returning to a second event on the same one.
    events = sorted(order, key=lambda event: (
        ranked[event], sum(other[0] == event[0] for other in order[:order.index(event)])))[:MAX_EVENTS]

    def hold(route, start, seconds):
        return [(action, start, start + seconds) for action in route]

    def tap(action, *times):
        return [(action, t, t + 0.1) for t in times]

    def back(route):
        away = tuple(opposite(action) for action in route)
        return away if None not in away else ()

    def sideways(route):
        across = [name for name in movers if name not in route and abs(_cosine(headings[name,], headings[route])) < 0.9]
        # Turning controls and directions blocked at the start do not move by themselves.
        return across or [name for name in named if name not in movers and name not in route + back(route)]

    def interaction_priority(name):
        return not {"use", "interact", "activate"}.intersection(_tokens(name))

    # A delayed state change may enable an interaction elsewhere. Repeat the
    # same outward trip in fresh runs so an earlier tap cannot consume it.
    setup = []
    interactions = []
    deferred = []
    for route, at in events:
        if len(route) != 1 or at <= HELD[1] or not back(route) or _interrupted(tracks[route]):
            continue
        leg = at - PRESS
        outward = hold(route, PRESS, leg)
        trip = outward + hold(back(route), at, leg)
        setup = trip
        home = at + leg
        # A way blocked on the first trip might now be open. Allow one
        # additional sample interval beyond the original interruption.
        cross = next((r for r in routes if len(r) == 1 and r[0] in sideways(route)
                      and _interrupted(tracks[r])), None)
        for action in sorted(taps, key=interaction_priority):
            interactions.append(("return_use", trip + tap(action, home + 0.1)))
            if cross:
                travel = _interrupted(tracks[cross]) - PRESS + 0.2
                approach = trip + hold(cross, home, travel)
                interactions.append(("approach_use", approach + tap(action, home + travel + 0.1)))
            else:
                interactions.append(("visit", outward + tap(action, at + 0.1)))
        if interactions:
            setup = interactions[0][1]
            if not cross and len(taps) > 1:
                # Preserve the initial mix of movement tests for ambiguous actions.
                deferred, interactions = interactions, []
        break

    def follow(index, event):
        """Yield cases for one event, most informative first."""
        route, at = event
        leg, sides, away = at - PRESS, sideways(route), back(route)
        ends = (sides[0], sides[1 % len(sides)]) if sides else ()

        def offset(side, seconds):
            return "offset", hold([side], PRESS, seconds) + hold(route, PRESS + seconds, 1.2)

        def visit(tapped):
            return "visit", hold(route, PRESS, leg) + tap(tapped, at + 0.1)

        def again():
            # Leave past the start and return, so the event can happen again.
            step = leg + 0.2
            return "again", (hold(route, PRESS, step) + hold(away, PRESS + step, step)
                             + hold(route, PRESS + 2 * step, step))

        def chain():
            # Return to the start, then reach an event in another direction.
            other = next((r for r, _ in events if r != route and not set(r) & set(route)), None)
            if other == away:
                return "chain", hold(route, PRESS, leg) + hold(away, at, leg + 1.2)
            return other and ("chain", hold(route, PRESS, leg) + hold(away, at, leg)
                              + hold(other, at + leg, 1.2))

        tapped = [taps[(index + i) % len(taps)] for i in range(len(taps))]
        if index == 0 and deferred:
            tapped.sort(key=interaction_priority)
        # Unequal offsets on the two sides also tell a symmetric boundary apart.
        yield offset(ends[0], 0.15) if ends else None
        yield again() if away else None
        yield visit(tapped[0]) if tapped else None
        if index == 0:
            yield from deferred
        yield offset(ends[1], 0.3) if ends else None
        yield chain() if away else None
        for side, seconds in zip(ends * 2, (0.3, 0.15, 0.1, 0.45)):
            yield offset(side, seconds)
        for name in tapped[1:]:
            yield visit(name)

    def explore():
        """Yield longer routes, starting with directions where nothing happened."""
        singles = sorted((r for r in routes if len(r) == 1), key=lambda r: any(e[0] == r for e in events))
        for flip in (0, 1):
            for i, route in enumerate(singles):
                if taps and (i + flip) % 2 == 0:
                    yield "sweep", hold(route, PRESS, 1.6) + tap(taps[(i // 2) % len(taps)], 0.4, 0.7, 1.0, 1.3, 1.6)
                elif _interrupted(tracks[route]) is None and math.hypot(*_speeds(tracks[route])[-1]) > CHANGE:
                    yield "far", hold(route, PRESS, 3.0)
        for i, route in enumerate(singles):
            across = sideways(route)
            if across:
                yield "corner", hold(route, PRESS, 1.2) + hold([across[i % len(across)]], PRESS + 1.2, 1.2)

    lanes = [follow(i, event) for i, event in enumerate(events)]
    lanes.insert(min(2, len(lanes)), explore())
    if interactions:
        # Keep the first pair together, then rotate through alternate actions.
        lanes[2:2] = [iter(interactions[::2]), iter(interactions[1::2])]
    if expiry:
        if not setup or setup[-1][2] >= expiry:
            changed = next((name for name in taps if onsets[name,]), None)
            setup = tap(changed or taps[0], PRESS) if taps else []
        # Leave the mover away from spawn so a missed position reset is observable.
        step = setup[-1][2] + 0.1 if setup else PRESS
        if steers and step + 0.4 < expiry:
            setup = setup + hold([steers[0]], step, 0.4)
        lanes.insert(0, iter([("restart", setup + tap(restart, expiry + 0.4))]))

    def timeline(case):
        return [(e["t"], e["action"], e["pressed"]) for e in case["plan"]["timeline"]]

    seen, names, extra = [timeline(case) for case in cases], {case["name"] for case in cases}, []
    while lanes and len(extra) < limit:
        for lane in list(lanes):
            for row in lane:
                if not row:
                    continue
                name, holds = row
                holds = [(action, round(start, 2), round(end, 2)) for action, start, end in holds]
                actions = list(dict.fromkeys(action for action, *_ in holds))
                duration = max(DURATION, float(math.ceil(max(end for *_, end in holds) + 0.2 - 1e-9)))
                if name == "restart":
                    # Keep the probe budget independent of how long the round lasts.
                    samples = sorted({*SAMPLES, round(expiry - 0.2, 1), holds[-1][1],
                                      round(expiry + 0.6, 1), duration})
                else:
                    samples = [round(i * 0.2, 1) for i in range(round(duration / 0.2) + 1)]
                # Leave out probes that did not survive one of these inputs.
                kept = [paths for used, _, paths in seeds if set(used) <= set(actions)]
                paths = [path for path in kept[0] if all(path in other for other in kept)]
                # The start of the last hold keeps names unique and readable.
                case = _case("sequence", f"{name}@{holds[-1][1]:g}s", actions, holds, paths, duration, samples)
                if timeline(case) in seen or case["name"] in names:
                    continue
                seen.append(timeline(case))
                names.add(case["name"])
                extra.append(case)
                break
            else:
                lanes.remove(lane)
            if len(extra) == limit:
                break
    return extra
