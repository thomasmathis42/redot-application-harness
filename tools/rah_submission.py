"""Render one completed gameplay check as a standalone Markdown report."""

from rah_groups import PLACED, _cut, _inputs, _place, _some, _text, _values
from rah_repair import _describe


def _code(value):
    # Preserve whitespace in compared strings while keeping game text on one line.
    return "`" + _cut(value, 400).replace("`", r"\u0060") + "`"


def _verdict(report):
    counts = report["verification"]
    if "repair" in report:
        return "Repair verified" if report["repair"]["verified"] else "Repair not verified"
    if counts["mismatch"]:
        return "Mismatch found"
    if counts["inconclusive"] or not report["ok"]:
        return "Inconclusive"
    if report.get("not_rerun"):
        return "Partial retest. Only selected cases were checked"
    if report["compared"]:
        return "No differences found in the sampled reference comparison"
    if not counts["verified"]:
        return "Diagnostic only. Gameplay rules were not checked"
    if counts["unchecked"]:
        return "Partially checked. The sampled rules passed"
    return "Verified for the sampled rules"


def _summary(report):
    counts = report["verification"]
    rules = sum(c.get("expectation_count", 0) for c in report["cases"])
    scope = ["Reference comparison"] if report["compared"] else []
    if rules:
        scope.append(f"{rules} planned rule check{'s' if rules != 1 else ''}")
    total = report["case_count"]
    statuses = ", ".join(f"{n} {key}" for key, n in counts.items() if n)
    lines = ["# Gameplay QA report", "", f"**Verdict** {_verdict(report)}.", "",
             f"- **Scope** {' and '.join(scope) or 'Runtime diagnostics'}.",
             f"- {total} sampled case{'s' if total != 1 else ''} ({statuses})."]
    if report["compared"] and counts["unchecked"]:
        lines.append("- Unchecked cases had no explicit rules. Reference samples were compared.")
    if skipped := report.get("not_rerun"):
        lines.append(f"- **{len(skipped)} not rerun** {_some([_code(_text(c, 80)) for c in skipped], 3)}.")
    if report.get("catalog_truncated"):
        lines.append("- Discovery catalog truncated. Coverage is limited to the available entries.")
    if deferred := report.get("coverage", {}).get("deferred"):
        lines.append(f"- **Deferred follow-ups** {len(deferred)}.")
    if repair := report.get("repair"):
        keys = ("fixed", "remaining", "regressions", "untested", "inconclusive")
        lines.append("- **Repair cases** " + ", ".join(f"{len(repair[k])} {k}" for k in keys) + ".")
        for key in keys[1:]:
            if repair[key]:
                lines.append(f"- **{key.title()}** " + _some([_code(_text(n, 80)) for n in repair[key]], 4) + ".")
        if repair["inconclusive"]:
            lines.append("- A complete, comparable before and after sample is missing for those cases.")
        for item in repair["evidence"]:
            if item["case"] in repair["fixed"]:
                rule = f"{item['path']} {item['op']} {_text(item['expected'])}"
                lines.append(f"- **Fixed example** {_code(_text(item['case'], 80))} {_code(rule)}"
                             f" changed from {_code(_describe(item['before']))} to {_code(_describe(item['after']))}.")
                break
    return lines


def _recent(case, first):
    rate = case.get("physics_fps")
    inputs, _ = _inputs(case, first, brief=True)
    hz = f" ({rate} Hz)" if rate else ""
    return f"- **Recent inputs**{hz} {_code(inputs)}."


def _entry(cause, groups, cases):
    first = cause["first"]
    name = first["case"]
    case = cases[name]
    members = [groups[gid] for gid in cause["groups"]]
    group = next(g for g in members if g["first"] == first)
    finding = case["findings"][group["members"][name][0]]
    frame = f"frame {first['frame']}" if first.get("frame") is not None else "frame unknown"
    kind = first["kind"].replace("_", " ")
    ids = _some(cause["groups"], 6)
    affected = {n for g in members for n in g["members"]}
    count = sum(len(indices) for g in members for indices in g["members"].values())
    lines = ["", f"## {cause['id']} ({ids}) - {kind} ({first['severity']})", "",
             f"- Seen in {len(affected)} of {len(cases)} cases ({count} recorded finding{'s' if count != 1 else ''}).",
             f"- Case {_code(_text(name, 80))}, {frame} ({case['verification']}).", _recent(case, first)]
    values = _values(finding)
    if first["kind"] == "paused_input":
        values = values.replace("expected ", "control ", 1)
    details = [_place(finding), values, _text(finding.get("message", ""))]
    extra = [f"{k.replace('_', ' ')} {_text(v, 80)}" for k, v in finding.items() if k not in PLACED]
    details.append(_some(extra, 3))
    evidence = " ".join(_code(d) for d in details if d)
    if evidence:
        lines.append(f"- **Evidence** {evidence}.")
    # A simultaneous state sample can clarify an otherwise ambiguous display change.
    related = (case["findings"][i] for g in members for i in g["members"].get(name, []))
    for row in related:
        if (first.get("frame") is not None and row.get("frame") == first["frame"]
                and _place(row) != _place(first) and type(row.get("actual")) in (int, float, bool)):
            lines.append(f"- **Same frame** {_code(_place(row))} {_code(_values(row))}.")
            break
    if cause["sites"]:
        sites = [_code(f"{_text(s['script'])}:{s['line']} {_text(s.get('function') or 'declaration')}")
                 for s in cause["sites"][:2]]
        lines.append(f"- **Possible writers** {', '.join(sites)}.")
    return lines


def submission(report: dict) -> str:
    """Use the check's original case verdicts, group membership and replay evidence."""
    lines = _summary(report)
    causes = report["diagnosis"]["causes"]
    if not causes:
        lines.extend(["", "No findings in the sampled behavior."])
    else:
        lines.extend(["", "Suggested causes are unconfirmed. Each entry shows one example from its symptom groups "
                      "(g). Input times use physics ticks."])
        groups = {g["id"]: g for g in report["groups"]}
        cases = {c["name"]: c for c in report["cases"]}
        for cause in causes:
            if cause["first"]["kind"] == "findings_omitted":
                lines.append("- The player report omitted additional findings. Rerun after fixing the listed issues.")
                continue
            lines.extend(_entry(cause, groups, cases))
    return "\n".join(lines)
