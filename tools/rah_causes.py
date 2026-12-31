"""Suggest relationships between whole symptom groups, keeping the evidence intact."""

from collections import defaultdict
from decimal import Decimal
import math
import re

from rah_diagnose import _number
from rah_groups import numeric_slots
from rah_scenarios import CLOCK_WORDS, _tokens


def _display(f):
    """Compare numeric slots, retaining literals and unchanged slot positions."""
    old, new = f.get("expected"), f.get("actual")
    if not isinstance(old, str) or not isinstance(new, str):
        return None
    slots = numeric_slots(old, new)
    if not slots:
        return None
    caption, changes = slots
    edits = tuple((i, Decimal(x), Decimal(y)) for i, x, y in changes)
    if all(x != y for _, x, y in edits):
        return caption, edits


def _place(f):
    return f["kind"], f["path"], f.get("where")


def _mismatch(f):
    return (f["kind"] in ("expectation_failed", "probe_divergence") and f.get("frame") is not None
            and f.get("reason", "mismatch") == "mismatch" and f.get("op", "eq") == "eq")


def _state_key(group, rows):
    """Require corroboration beyond a shared property or writer."""
    handler = group.get("input_handler")
    if not handler:
        return None
    trigger = handler["action"], handler.get("script"), handler.get("line")
    changes = {(_place(f), f["expected"], f["actual"]) for _, f in rows}
    if len({place for place, _, _ in changes}) > 1:
        return trigger, frozenset(changes)
    return trigger, frozenset((place, Decimal(str(y)) - Decimal(str(x))) for place, x, y in changes)


def _clock(f, hz):
    """Only infer whole seconds from an explicitly named clock."""
    words = set(_tokens(f["path"].rsplit(":", 1)[-1]))
    if words & {"ticks", "tick", "frames"}:
        if not hz:
            return None
    elif words & CLOCK_WORDS:
        hz = 1
    else:
        return None
    x, y = f["expected"], f["actual"]
    if 0 <= x <= 1e9 and 0 <= y <= 1e9:
        return math.ceil(x / hz), math.ceil(y / hz)


def _display_key(rows, states, clocks):
    displays = [_display(f) for _, f in rows]
    if not all(displays) or len({_place(f) for _, f in rows}) != 1:
        return None, None
    # Existing groups may already span different captions. Require the same
    # slots and offsets throughout, and match the first caption across groups.
    offsets = {tuple((i, y - x) for i, x, y in edits) for _, edits in displays}
    if len(offsets) != 1:
        return None, None
    key = _place(rows[0][1]), displays[0][0], offsets.pop()
    # Only a single changed field can point unambiguously to a state sample.
    last = {}
    for (case, f), (caption, edits) in zip(rows, displays):
        if len(edits) != 1:
            return key, None
        slot, x, y = edits[0]
        seconds = bool(re.match(r"\s*s(?:ec(?:onds?)?)?\b", caption[slot // 2 + 1], re.I))
        pair = case, f["kind"], x, y, seconds
        last[pair] = max(last.get(pair, 0), f["frame"])
    matches = set()
    for pair, end in last.items():
        candidates = {gid for frame, gid in states.get(pair[:4], ()) if frame <= end}
        if pair[-1]:
            candidates.update(clocks.get((*pair[:4], end), ()))
        if len(candidates) != 1:
            return key, None
        matches.update(candidates)
    return key, matches.pop() if len(matches) == 1 else None


def probable_causes(cases, groups):
    """Return a deterministic partition of group IDs. Links are hypotheses only."""
    findings = {c["name"]: c["findings"] for c in cases}
    rates = {c["name"]: c.get("physics_fps") for c in cases}
    clocks = defaultdict(set)
    states, displays, keys = defaultdict(list), {}, {}
    for group in groups:
        gid = group["id"]
        keys[gid] = ("single", gid)
        rows = [(name, findings[name][i]) for name, indices in group["members"].items() for i in indices]
        if not all(_mismatch(f) for _, f in rows):
            continue
        if all(_number(f.get("expected")) and _number(f.get("actual")) for _, f in rows):
            if state := _state_key(group, rows):
                keys[gid] = ("state", state)
            for name, f in rows:
                pair = name, f["kind"], Decimal(str(f["expected"])), Decimal(str(f["actual"]))
                states[pair].append((f["frame"], gid))
                if seconds := _clock(f, rates[name]):
                    clocks[(name, f["kind"], *seconds, f["frame"])].add(gid)
        else:
            displays[gid] = rows

    mirrors = defaultdict(dict)
    for gid, rows in displays.items():
        key, source = _display_key(rows, states, clocks)
        if key:
            keys[gid] = ("display", key)
        if source:
            place, caption, ((slot, _),) = key
            mirrors[keys[source]].setdefault((place, caption, slot), []).append(gid)
    for state, fields in mirrors.items():
        # The same values in competing display fields cannot identify the mirror.
        if len(fields) == 1:
            ids, = fields.values()
            for gid in ids:
                keys[gid] = state

    buckets = defaultdict(list)
    for group in groups:
        buckets[keys[group["id"]]].append(group)
    causes = []
    for (kind, _), members in buckets.items():
        ids = [g["id"] for g in members]
        if len(ids) == 1:
            reason = "No clear link to another group."
        elif kind == "display":
            reason = "The same numeric fields in the same text show matching offsets."
        elif any(gid in displays for gid in ids):
            reason = "Display values match state evidence in the same case, allowing whole seconds for clocks."
        else:
            reason = "Matching state changes share a possible input handler."
        first = min((g["first"] for g in members), key=lambda f: f.get("frame", 0))
        sites = []
        # Prefer the state writer over the code that renders the value.
        for group in sorted(members, key=lambda g: g["id"] in displays):
            for site in group["sites"]:
                if len(sites) < 3 and site not in sites:
                    sites.append(site)
        causes.append(dict(id=f"c{len(causes) + 1}", groups=ids, reason=reason, first=first, sites=sites))
    return causes
