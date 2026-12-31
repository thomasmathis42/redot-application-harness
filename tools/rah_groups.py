"""Summarize likely related symptoms without changing the evidence in cases."""

import json
import re
from os.path import commonprefix

from rah_diagnose import _clean, _number, _show
from rah_timeline import player_frame

OPS = {"eq": "", "ne": "not ", "lt": "< ", "le": "<= ", "gt": "> ", "ge": ">= ", "contains": "containing "}
INPUTS = ("action", "key", "mouse_button", "joy_button", "call")
# Fields with their own place in a diagnosis line. Any other evidence is appended.
PLACED = {"kind", "severity", "guidance", "path", "where", "frame", "t", "index", "expected", "actual",
          "op", "reason", "file", "line", "script", "message"}


def numeric_slots(old, new):
    """Keep whole numbers and their positions when only the counters change."""
    a, b = (re.split(r"([+-]?[0-9]+(?:\.[0-9]+)?)", s) for s in (old, new))
    if a[::2] == b[::2]:
        edits = tuple((i, a[i], b[i]) for i in range(1, len(a), 2) if a[i] != b[i])
        if edits:
            return tuple(a[::2]), edits


def _change(old, new):
    if type(old) in (int, float) and type(new) in (int, float):
        return "higher" if new > old else "lower"
    if isinstance(old, str) and isinstance(new, str):
        # A counter alone cannot link a sparse reading to an unrelated event
        # that happened to occur on the same tick in another case.
        if slots := numeric_slots(old, new):
            return json.dumps(["counters", slots[1]])
        # A recurring text edit can be surrounded by changing counters or names.
        start = len(commonprefix([old, new]))
        end = len(commonprefix([old[start:][::-1], new[start:][::-1]]))
        return old[start:len(old) - end], new[start:len(new) - end]
    return json.dumps([old, new], sort_keys=True)


def _events(findings):
    """Collect simultaneous mismatches by onset, keeping later samples with them."""
    events, onset = {}, {}
    order = sorted(enumerate(findings), key=lambda row: row[1].get("frame") or 0)
    for index, f in order:
        kind, frame = f["kind"], f.get("frame")
        if (kind in ("expectation_failed", "probe_divergence") and frame is not None
                and f.get("reason", "mismatch") == "mismatch" and f.get("op", "eq") == "eq"):
            change = _change(f.get("expected"), f.get("actual"))
            symptom = (f["path"], f.get("where"), change)
            key = kind, onset.setdefault((kind, symptom), frame)
        else:
            # Runtime diagnostics, missing data and other rules need their own evidence.
            details = {k: v for k, v in f.items() if k not in ("frame", "t", "count", "index")}
            if kind == "expectation_failed" and f.get("reason") == "mismatch" and f.get("op") != "eq":
                details.pop("actual", None)
            elif kind == "combined_motion":
                details = {"path": f["path"]}
            key = kind, json.dumps(details, sort_keys=True)
            symptom = None
        events.setdefault(key, []).append((index, f, symptom))
    return events


def group_findings(cases, locations):
    """Return report-local groups in case order, then earliest observation order."""
    groups, recurring, simultaneous, text_groups = [], {}, {}, {}
    for case in cases:
        name = case["name"]
        for (kind, onset), rows in _events(case["findings"]).items():
            _, first, symptom = rows[0]
            symptoms = frozenset(row[2] for row in rows)
            if len(symptoms) > 1:
                # Require two shared changes at the same onset. A common property
                # alone (for example, position in two different events) is weak evidence.
                candidates = simultaneous.setdefault((kind, onset), [])
                group = next((g for prior, g in candidates if len(prior & symptoms) >= 2), None)
            else:
                signature = symptom or onset
                if symptom and symptom[2] in ("higher", "lower"):
                    signature = symptom, first["expected"], first["actual"]
                group = recurring.get((kind, signature))
            if group is None:
                fields = ("kind", "severity", "frame", "t", "path", "where", "expected", "actual",
                          "reason", "message", "op", "file", "line")
                evidence = {k: first[k] for k in fields if k in first}
                label = kind.replace("_", " ")
                if "path" in first:
                    label += " on " + first["path"]
                if len(symptoms) > 1:
                    label += f" ({len(symptoms)} simultaneous changes)"
                group = dict(id=f"g{len(groups) + 1}", label=label, cases=[], count=0,
                             first=dict(case=name, **evidence), sites=[], members={})
                groups.append(group)
                if len(symptoms) > 1:
                    candidates.append((symptoms, group))
                else:
                    recurring[kind, signature] = group
            if len(symptoms) > 1:
                for change in symptoms:
                    if isinstance(change[2], tuple) and any(change[2]):
                        text_groups.setdefault((kind, change), {})[group["id"]] = group
            if name not in group["cases"]:
                group["cases"].append(name)
            group["members"].setdefault(name, []).extend(index for index, _, _ in rows)
            group["count"] += len(rows)
            for index, _, _ in rows:
                for site in locations.get((name, index), ()):
                    if "action" in site:
                        if group["first"]["case"] == name and index == rows[0][0]:
                            group.setdefault("input_handler", site)
                        continue
                    if len(group["sites"]) < 3 and site not in group["sites"]:
                        group["sites"].append(site)
    # A sparse sample may capture only a label update. Link it to the richer
    # event only if the same text edit identifies exactly one such group.
    order = {case["name"]: i for i, case in enumerate(cases)}
    for key, matches in text_groups.items():
        if key not in recurring or len(matches) != 1:
            continue
        short = recurring[key]
        rich, = matches.values()
        groups.remove(short)
        rich["count"] += short["count"]
        for name, indexes in short["members"].items():
            rich["members"].setdefault(name, []).extend(indexes)
        rich["cases"] = sorted(rich["members"], key=order.get)
        for site in short["sites"]:
            if len(rich["sites"]) < 3 and site not in rich["sites"]:
                rich["sites"].append(site)
    return groups


def _cut(text, limit):
    """Keep one bounded line, with invisible characters escaped."""
    text = text if len(text) <= limit else text[:limit - 3] + "..."
    return "".join(c if c.isprintable() else json.dumps(c)[1:-1] for c in text)


def _text(value, limit=160):
    if isinstance(value, list):
        value = ", ".join(map(str, value))
    return _cut(" ".join(_clean(value).split()), limit)


def _some(items, limit, more="more"):
    extra = len(items) - limit
    return ", ".join(items[:limit]) + (f", +{extra} {more}" if extra > 0 else "")


def _values(f):
    """Show expected and actual, keeping the first difference of long values visible."""
    if f["kind"] in ("probe_divergence", "paused_input"):
        f = {"expected": None, "actual": None, **f}  # diagnose() omits null fields.
    shown = {k: json.dumps(_show(f[k]), ensure_ascii=False) for k in ("expected", "actual") if k in f}
    if len(shown) == 2 and max(map(len, shown.values())) > 80:
        start = len(commonprefix(list(shown.values()))) - 20
        if start > 0:
            shown = {k: "..." + v[start:] for k, v in shown.items()}
    hidden = len(set(shown.values())) == 1 < len(shown) and f.get("op", "eq") == "eq"
    shown = {k: _cut(v, 80) for k, v in shown.items()}
    if "expected" in shown:
        shown["expected"] = OPS.get(f.get("op"), "") + shown["expected"]
    reason = f.get("reason", "mismatch")
    if hidden and reason == "mismatch":
        shown["actual"] += " (difference trimmed from the report)"
    if reason == "missing":
        shown["actual"] = "no trustworthy sample"
    elif reason != "mismatch" and "actual" in shown:
        shown["actual"] += f" ({_text(reason)})"
    return ", ".join(f"{k} {v}" for k, v in shown.items())


def _place(f):
    if "path" in f:
        return _text(f["path"]) + _text(f.get("where") or "")
    if "file" in f:
        return _text(f["file"]) + (f":{f['line']}" if f.get("line") else "")
    return ""


def _inputs(case, f, *, brief=False):
    """Return a sentence on inputs and the actions pressed before a timed observation."""
    plan = case.get("replay")
    timeline = plan.get("timeline", []) if isinstance(plan, dict) else None
    if not isinstance(timeline, list):
        return "Inputs unknown.", set()
    frame, rate = f.get("frame"), case.get("physics_fps")
    if rate:
        timeline = [dict(e, t=e["tick"] / rate) if isinstance(e, dict) and type(e.get("tick")) is int else e
                    for e in timeline]
    # A rejected plan can hold malformed events. Its own finding explains them.
    events = sorted((e for e in timeline if isinstance(e, dict) and _number(e.get("t")) and 0 <= e["t"] <= 600),
                    key=lambda e: e["t"])
    timed = frame is not None and rate and ("t" in f or f["kind"] == "expectation_failed")
    if timed:
        # Samples precede inputs of their own physics tick, so those cannot be triggers.
        events = [e for e in events if player_frame(e["t"], rate) < frame]
    if brief and not timed:
        return "input timing unknown", set()
    if brief and all(isinstance(e.get("action"), str) for e in events):
        # Include press lengths through the observation, without looking ahead.
        released, presses = {}, []
        for e in reversed(events):
            action = e["action"]
            tick = player_frame(e["t"], rate)
            if e.get("pressed", True):
                duration = released.get(action, frame) - tick
                held = " (still down)" if action not in released else ""
                presses.append(f"press {_text(action, 60)} at {tick} for {duration} tick{'s' if duration != 1 else ''}{held}")
                if len(presses) == 3:
                    break
            else:
                released[action] = tick
        earlier = sum(bool(e.get("pressed", True)) for e in events) - len(presses)
        if earlier:
            presses.append(f"{earlier} earlier presses")
        return ", ".join(reversed(presses)) or "no prior input", set()
    if brief:
        earlier = len(events) - 4
        events = events[-4:]
    rows = []
    for e in events:
        kind = next((k for k in INPUTS if k in e), None)
        name = _text(e[kind], 60) if kind else _text([k for k in e if k != "t"], 60)
        verb = "" if kind in (None, "call") else "press " if e.get("pressed", True) else "release "
        at = f"tick {player_frame(e['t'], rate)}" if brief else f"{e['t']:g}s"
        rows.append(f"{verb}{'' if kind in (None, 'action') else kind + ' '}{name} at {at}")
    if not timed:
        return (f"Case inputs (timing unknown) | {_some(rows, 4)}." if rows else
                "No timed inputs in this case."), set()
    pressed = {e["action"] for e in events if isinstance(e.get("action"), str) and e.get("pressed", True)}
    if brief:
        if earlier > 0:
            rows.insert(0, f"{earlier} earlier inputs")
        return ", ".join(rows) or "no prior input", pressed
    return (f"Prior inputs, latest first | {_some(rows[::-1], 4, 'earlier')}." if rows else
            "No input before it."), pressed


def _line(group, by_name, total):
    """Describe one group from its first observation, then its other symptoms and leads."""
    name, members = group["first"]["case"], group["members"]
    first = by_name[name]["findings"][members[name][0]]
    kind, place = first["kind"], _place(first)
    frame = f"frame {first['frame']} of " if "frame" in first else ""
    details = [_text(first["message"], 300)] if "message" in first else []
    if values := _values(first):
        details.append(values)
    details += [f"{k.replace('_', ' ')} {_text(v)}" for k, v in first.items() if k not in PLACED]
    parts = [f"{group['id']} [{first['severity']}] {kind.replace('_', ' ')}{' at ' + place if place else ''}"
             f" ({frame}{_text(name, 80)}){' | ' + ', '.join(details) if details else ''}."]

    others = {}
    for case in group["cases"]:
        for index in members[case]:
            f = by_name[case]["findings"][index]
            if _place(f) != place and _place(f) not in others:
                context = [f"frame {f['frame']}"] if "frame" in f and f["frame"] != first.get("frame") else []
                context += [_text(case, 80)] if case != name else []
                others[_place(f)] = f" ({_values(f)}{', ' + ', '.join(context) if context else ''})"
    if others:
        # Values are bounded, but a dozen locations stay visible for follow-up probes.
        parts.append("Also " + _some([p + (v if i < 3 else "") for i, (p, v) in enumerate(others.items())], 12) + ".")

    inputs, pressed = _inputs(by_name[name], first)
    parts.append(inputs)
    parts.append(f"Seen in {len(group['cases'])} of {total} cases ({_some([_text(c, 80) for c in group['cases']], 6)}),"
                 f" {group['count']} finding{'s' if group['count'] != 1 else ''}.")
    leads = [f"{_text(s['script'])}:{s['line']} {_text(s['function'] or 'declaration', 80)} ({_text(s['reason'])})"
             for s in group["sites"]]
    handler = group.get("input_handler")
    if handler and handler["action"] in pressed:
        leads.append(f"{_text(handler['script'])}:{handler['line']} {_text(handler['function'], 80)}"
                     f" (handles {_text(handler['action'], 60)})")
    if not leads and "script" in first:
        leads.append(f"{_text(first['script'])} (script on this node)")
    if leads:
        parts.append(f"Possible causes | {' | '.join(leads)}.")
    if first.get("guidance") and (not leads or kind not in ("expectation_failed", "probe_divergence")):
        parts.append(_text(first["guidance"], 300))
    return " ".join(parts)


def brief_report(cases, causes, groups, counts, skipped):
    """Give one replayable observation per lead without upgrading a check's verdict."""
    by_name = {c["name"]: c for c in cases}
    by_id = {g["id"]: g for g in groups}
    status = [f"{n} {key}" for key, n in counts.items() if n]
    if skipped:
        status.append(f"{len(skipped)} not rerun")
    lines = ["Sampled cases | " + ", ".join(status)]
    if not causes:
        return lines[0] + ". No findings in sampled behavior."
    lines[0] += ". Suggested causes are unconfirmed."
    for cause in causes:
        f = cause["first"]
        case = by_name[f["case"]]
        name = _text(case["name"], 80)
        frame = f" frame {f['frame']}" if "frame" in f else ""
        place = _place(f)
        if f["kind"] not in ("expectation_failed", "probe_divergence"):
            place = (f["kind"].replace("_", " ") + " " + place).strip()
        group = next(by_id[gid] for gid in cause["groups"] if by_id[gid]["first"] == f)
        raw = case["findings"][group["members"][f["case"]][0]]
        detail = _values(raw) or _text(raw.get("message", ""), 120)
        extra = [f"{k.replace('_', ' ')} {_text(v, 80)}" for k, v in raw.items() if k not in PLACED]
        if extra:
            detail = ", ".join(filter(None, (detail, _some(extra, 3))))
        inputs, _ = _inputs(case, f, brief=True)
        ids = _some(cause["groups"], 4)
        parts = [f"{cause['id']} ({ids}) [{f['severity']}]", f"{name}{frame}", inputs,
                 f"{place} {detail}".strip()]
        # Prefer simultaneous state. A display can also echo a state value
        # sampled on a different tick, which needs its own frame label.
        related = (case["findings"][i] for gid in cause["groups"]
                   for i in by_id[gid]["members"].get(f["case"], []))
        other = None
        for row in related:
            if not frame or _place(row) == _place(f) or type(row.get("actual")) not in (int, float, bool):
                continue
            if row.get("frame") == f["frame"]:
                other = row
                break
            if isinstance(f.get("actual"), str) and "frame" in row and not other:
                other = row
        if other:
            when = "" if other["frame"] == f["frame"] else f"frame {other['frame']} "
            parts.append(f"{when}{_place(other)} {_values(other)}")
        if cause["sites"]:
            sites = [f"{_text(s['script'], 100)}:{s['line']}" for s in cause["sites"][:2]]
            parts.append(("possible writer " if len(sites) == 1 else "possible writers ") + ", ".join(sites))
        lines.append(" | ".join(parts))
    return "\n".join(lines)


def consolidated_diagnosis(cases, groups):
    """Return one text covering every group, with counts. Inputs are only read.

    Groups and code locations are leads, so the text never names a cause.
    """
    affected = [case["name"] for case in cases if case["findings"]]
    count, total = sum(len(case["findings"]) for case in cases), len(cases)
    if count:
        by_name = {case["name"]: case for case in cases}
        lines = [f"{count} finding{'s' if count != 1 else ''} in {len(affected)} of {total} cases,"
                 f" {len(groups)} likely distinct group{'s' if len(groups) != 1 else ''}. Causes are not confirmed."]
        lines += [_line(group, by_name, total) for group in groups]
    else:
        lines = [f"No findings in {total} case{'s' if total != 1 else ''}. Only sampled behavior was checked."]
    return dict(text="\n".join(lines), finding_count=count, group_count=len(groups), affected_cases=affected)
