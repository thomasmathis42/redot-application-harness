"""Render a detailed Markdown report from recorded evidence without confirming causes."""

import json
import re

from rah_diagnose import MACHINE_PATH, _clean, _number
from rah_groups import INPUTS, _cut, _inputs, _place, _some, _text, _values
from rah_repair import _describe, _rules
from rah_submission import _code, _entry, _summary
from rah_timeline import player_frame

MAX_STATES = 8
MAX_EARLIER = 4
MAX_EVENTS = 12
MAX_GROUPS = 6
MAX_SOURCES = 32
MAX_SOURCE_LINES = 24
MAX_SOURCE_WIDTH = 200
# The deep report replaces these short lines from the submission with fuller sections.
EXPANDED = ("- **Recent inputs**", "- **Same frame**", "- **Possible writers**")


def _count(n, noun):
    return f"{n} {noun}{'s' if n != 1 else ''}"


def _index(report):
    return {g["id"]: g for g in report["groups"]}, {c["name"]: c for c in report["cases"]}


def _example(cause, groups, cases):
    """Return the case and full finding behind a cause's first observation."""
    first = cause["first"]
    case = cases[first["case"]]
    group = next(groups[gid] for gid in cause["groups"] if groups[gid]["first"] == first)
    return case, case["findings"][group["members"][first["case"]][0]]


def _timed(case, f):
    """Only observations on the physics clock can be ordered against inputs and samples."""
    return (f.get("frame") is not None and f.get("reason") != "missing" and bool(case.get("physics_fps"))
            and ("t" in f or f["kind"] == "expectation_failed"))


def _samples(case):
    """Pair each rule with its result. Mismatched lengths leave the pairing unknown."""
    if "expectation_results" not in case:
        return case.get("observations", [])
    rules, results = _rules(case), case.get("expectation_results", [])
    if len(rules) != len(results):
        return []
    return [dict(result, path=_clean(rule["path"])) for rule, result in zip(rules, results)]


def _observations(case, finding, owners, cause_id):
    """List what else was sampled at the same frame, then the property's earlier samples."""
    if not _timed(case, finding):
        return []
    frame, place, lines = finding["frame"], _place(finding), []
    rows = [f"{_code(_place(f))} {_code(_values(f))} ({owners[case['name'], i]})"
            for i, f in enumerate(case["findings"])
            if f is not finding and _timed(case, f) and f["frame"] == frame and _place(f)]
    if rows:
        lines.append(f"- **Also differs at frame {frame}** {_some(rows, MAX_STATES)}.")
    if isinstance(finding.get("actual"), str):
        related = [f"frame {f['frame']} {_code(_place(f))} {_code(_values(f))}"
                   for i, f in enumerate(case["findings"])
                   if _timed(case, f) and f["frame"] != frame and type(f.get("actual")) in (int, float, bool)
                   and owners[case["name"], i] == cause_id]
        if related:
            lines.append("- **Related state at other frames** " + _some(related, 3) + ".")

    samples = _samples(case)
    if not samples:
        return lines
    past = {}
    for row in samples:
        if row.get("frame") is not None and row["frame"] < frame:
            past.setdefault(row["path"], []).append(row)
    path = finding.get("path", "")
    node = path.partition(":")[0]

    def relevance(row):
        # State on the same node comes first, then state that has changed in this case.
        earlier = [r["actual"] for r in past.get(row["path"], []) if "actual" in r]
        changed = 1 if not earlier else 0 if any(v != row["actual"] for v in earlier) else 2
        return row["path"].partition(":")[0] != node, changed

    observed = "expectation_results" not in case
    passing = sorted((r for r in samples if r.get("frame") == frame and r["status"] in ("pass", "observed")
                      and r["path"] != path), key=relevance)
    states = [_code(f"{_text(r['path'])} = {_cut(json.dumps(r['actual'], ensure_ascii=False), 80)}") for r in passing]
    if observed:
        lines.append(f"- **Observed at frame {frame}** {_some(states, MAX_STATES) or 'no other saved values'}.")
    else:
        lines.append(f"- **Passes at frame {frame}** {_some(states, MAX_STATES) or 'no other passing rule'}.")
    if path:
        # Keep the latest samples but read them in time order.
        earlier = sorted(past.get(path, []), key=lambda r: r["frame"])
        shown = [f"{_code(_describe(r))} ({_text(r['status'])})" for r in earlier[-MAX_EARLIER:]]
        more = f" (+{len(earlier) - len(shown)} older)" if len(earlier) > len(shown) else ""
        lines.append(f"- **Earlier samples** of {_code(place)} {', '.join(shown) or 'none'}{more}.")
    return lines


def _history(case, finding):
    """List inputs in recorded order with their ticks, stopping before a timed observation."""
    plan = case.get("replay")
    timeline = plan.get("timeline", []) if isinstance(plan, dict) else None
    if not isinstance(timeline, list):
        return ["- **Input history** unknown."]
    if finding.get("reason") == "missing":
        return ["- **Input history** sample missing. Scheduled inputs may not have run."]
    rate, timed = case.get("physics_fps"), _timed(case, finding)
    rows, down = [], {}
    for event in timeline:
        if not isinstance(event, dict):
            continue  # A rejected plan can hold malformed events. Its own finding explains them.
        tick, t = event.get("tick"), event.get("t")
        if type(tick) is not int:
            if not _number(t) or not 0 <= t <= 600:
                continue
            tick = player_frame(t, rate) if rate else None
        # Samples precede inputs on their own tick, so those cannot have caused them.
        if timed and tick >= finding["frame"]:
            continue
        kind = next((k for k in (*INPUTS, "touch") if k in event), None)
        name = _text(event[kind], 60) if kind else ""
        pressed = event.get("pressed", True)
        words = [f"tick {tick}" if tick is not None else f"{t:g}s"]
        if kind == "call":
            words.append("call")
        elif kind:
            words.append("press" if pressed else "release")
            if kind != "action":
                words.append(kind.replace("_", " "))
            button = name
            if kind == "joy_button":
                button += " on device " + _text(event.get("device", 0))
            if pressed:
                down[kind, button] = f"{'' if kind == 'action' else kind.replace('_', ' ') + ' '}{button}"
            else:
                down.pop((kind, button), None)
        extra = [f"{k} {_text(v, 40)}" for k, v in event.items() if k not in ("t", "tick", "pressed", kind)]
        rows.append(_code(" ".join(filter(None, (*words, name, _some(extra, 3))))))
    hz = f" ({rate} Hz)" if rate else ""
    if not timed:
        return [f"- **Case inputs**{hz} {_some(rows, MAX_EVENTS) or 'none'}. "
                "Their order relative to this finding is unknown."]
    older = len(rows) - MAX_EVENTS
    lines = [f"- **Input history**{hz} {', '.join(rows[-MAX_EVENTS:]) or 'no prior input'}"
             + (f" (+{older} earlier)" if older > 0 else "") + "."]
    if down:
        lines.append(f"- **Still down at frame {finding['frame']}** "
                     + _some([_code(name) for name in down.values()], MAX_STATES) + ".")
    return lines


def _members(cause, groups):
    lines = ["- **Affected groups**"]
    for gid in cause["groups"][:MAX_GROUPS]:
        group = groups[gid]
        names = _some([_code(_text(name, 80)) for name in group["cases"]], 6)
        lines.append(f"  - `{gid}` {_code(_text(group['label']))}, {_count(group['count'], 'finding')} in "
                     f"{_count(len(group['cases']), 'case')} ({names}).")
    if (more := len(cause["groups"]) - MAX_GROUPS) > 0:
        lines.append(f"  - +{more} more.")
    if len(cause["groups"]) > 1:
        lines.append(f"- **Why linked** {_text(cause['reason'])}")
    return lines


def _source(location, rows):
    """Quote bounded source in a fence that its own backticks cannot close."""
    shown = [_cut(MACHINE_PATH.sub("<path>", str(row).rstrip().expandtabs(4)), MAX_SOURCE_WIDTH)
             for row in rows[:MAX_SOURCE_LINES]]
    ticks = max(map(len, re.findall("`+", "\n".join(shown))), default=0)
    fence = "`" * max(3, ticks + 1)
    lines = ["", f"Source near {location}", "", fence + "text", *shown, fence]
    if len(rows) > len(shown):
        lines.extend(["", f"{_count(len(rows) - len(shown), 'more context line')} omitted."])
    return lines


def _writers(cause, groups, case, finding, context, shown):
    """List code leads and quote each location once across the whole report."""
    leads = [("Possible writer", site, _text(site.get("reason", ""))) for site in cause["sites"]]
    _, pressed = _inputs(case, finding)
    for gid in cause["groups"] if _timed(case, finding) else ():
        handler = groups[gid].get("input_handler")
        if handler and handler["action"] in pressed:
            lead = "Input handler", handler, f"handles {_text(handler['action'], 60)}"
            if lead not in leads:
                leads.append(lead)
    lines, sources = [], []
    for label, site, reason in leads:
        key = site["script"], site["line"]
        location = _code(f"{_text(site['script'])}:{site['line']} {_text(site.get('function') or 'declaration')}")
        note = f" ({_code(reason)})" if reason else ""
        if key in shown:
            note += f", source under {shown[key]}"
        elif context.get(key):
            if len(shown) < MAX_SOURCES:
                shown[key] = cause["id"]
                sources.extend(_source(location, context[key]))
            else:
                note += ", source omitted for length"
        elif context:
            note += ", source unavailable"
        lines.append(f"- **{label}** {location}{note}.")
    if not cause["sites"]:
        script = finding.get("script")
        lines.append(f"- **Possible writers** none located{f'. Node script {_code(_text(script))}' if script else ''}.")
    return lines + sources


def _limitations(report, context):
    causes = report["diagnosis"]["causes"]
    lines = ["", "## Limitations", ""]
    if causes:
        lines.append("- Causes, group links and code locations are hypotheses.")
        lines.append("- Each cause shows one example. The JSON report keeps every finding.")
    lines.append("- Only sampled values were checked. Values between samples are unknown.")
    if any("expectation_results" not in c for c in report["cases"]):
        lines.append("- Cases without explicit rules record no passing states. Observed values are a partial sample.")
    unusable = sum(r["status"] not in ("pass", "mismatch")
                   for c in report["cases"] for r in c.get("expectation_results", []))
    if unusable:
        lines.append(f"- {_count(unusable, 'planned rule check')} had no usable sample.")
    if report.get("not_rerun"):
        lines.append("- Cases that were not rerun have no result for this version of the project.")
    if report.get("tolerance") is not None:
        lines.append(f"- Numeric tolerance is {_text(report['tolerance'])}.")
    if context or any(cause["sites"] for cause in causes):
        lines.append("- Source excerpts are partial. Strings and comments are hidden, indentation is flattened "
                     "and lines may be skipped. Possible callers and definitions match by name only." if context
                     else "- Source context was not supplied, so code locations have no excerpts.")
    return lines


def deep(report: dict, context: dict | None = None) -> str:
    """Expand each suggested cause with its samples, inputs, groups and optional source.

    context maps (script, line) to numbered source lines, guards and callers.
    """
    context = context or {}
    lines, causes = _summary(report), report["diagnosis"]["causes"]
    lines[0] = "# Detailed gameplay QA report"
    groups, cases = _index(report)
    owners = {(name, i): cause["id"] for cause in causes for gid in cause["groups"]
              for name, indices in groups[gid]["members"].items() for i in indices}
    if causes:
        lines.extend(["", "Suggested causes are unconfirmed. Inputs show the planned timeline in physics ticks. "
                      "A sample precedes any input on its own tick."])
    else:
        lines.extend(["", "No findings in the sampled behavior."])
    shown = {}
    for cause in causes:
        if cause["first"]["kind"] == "findings_omitted":
            lines.extend(["", "- The player report omitted additional findings. Rerun after fixing the listed issues."])
            continue
        case, finding = _example(cause, groups, cases)
        lines.extend(row for row in _entry(cause, groups, cases) if not row.startswith(EXPANDED))
        lines.extend(_observations(case, finding, owners, cause["id"]))
        lines.extend(_history(case, finding))
        lines.extend(_members(cause, groups))
        lines.extend(_writers(cause, groups, case, finding, context, shown))
    return "\n".join(lines + _limitations(report, context))
