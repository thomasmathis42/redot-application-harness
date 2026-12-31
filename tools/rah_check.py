"""Run commands in a trusted Redot project and verify their observable effects."""

from __future__ import annotations

from collections import Counter
from copy import copy
from itertools import islice
import json
import math
import operator
import os
from pathlib import Path
import sys
import tempfile
import time

if __name__ == "__main__":
    sys.dont_write_bytecode = True
    if getattr(sys.flags, "safe_path", sys.flags.isolated):
        sys.path.insert(0, str(Path(__file__).resolve().parent))

import rah_run
from rah_causes import probable_causes
from rah_coverage import expand, observations as range_observations
from rah_depth import deep
from rah_diagnose import _clean, _close, _count, _number, _probes, _show, diagnose
from rah_groups import brief_report, consolidated_diagnosis, group_findings
from rah_locate import locate
from rah_repair import _rules, repair_report
from rah_scenarios import PRESS, RELEASE, adapt, generate
from rah_submission import submission

MAX_RULES = MAX_PROBES = 128
ORDERED = {"lt": operator.lt, "le": operator.le, "gt": operator.gt, "ge": operator.ge}
EXPECT_GUIDANCE = {
    "missing": "No trustworthy sample exists at this time. Check that the run succeeds, lasts this long and can read the path.",
    "redacted": "The player concealed part of this value. Probe a non-sensitive property instead.",
    "type": "The sampled value has a different type. Check the path and the type of the expected value.",
    "mismatch": "Inspect code that writes this property at or before this frame, or correct the expectation.",
}


def check_rule(rule, duration, label):
    if not isinstance(rule, dict) or rule.keys() != {"at", "path", "op", "value"}:
        raise ValueError(label + " needs exactly at, path, op and value")
    at, path, op, value = (rule[key] for key in ("at", "path", "op", "value"))
    if not _number(at) or not 0 <= at <= duration:
        raise ValueError(label + ".at must be a number within the duration")
    if not isinstance(path, str) or not path:
        raise ValueError(label + ".path must be a nonempty string")
    try:
        number = _number(value) and math.isfinite(value)
    except OverflowError:
        number = False
    if op in ("eq", "ne"):
        valid, wanted = number or value is None or isinstance(value, (bool, str)), "a finite number, boolean, string or null"
    elif op == "contains":
        valid, wanted = isinstance(value, str) and bool(value), "a nonempty string"
    elif isinstance(op, str) and op in ORDERED:
        valid, wanted = number, "a finite number"
    else:
        raise ValueError(label + ".op must be eq, ne, lt, le, gt, ge or contains")
    if not valid:
        raise ValueError(f"{label}.value must be {wanted} for {op}")


def player_plan(plan):
    """Return the plan to play and the aliases of its expectation probes.

    Merge explicit times. For a repeating probe, sample the same node through
    "./" because the player rejects both duplicate paths and mixing every with at.
    """
    if not isinstance(plan, dict) or "expect" not in plan:
        return plan, {}
    native = {key: value for key, value in plan.items() if key != "expect"}
    _, _, duration = rah_run.prepare(native)
    rules, probes = plan["expect"], native.get("probes", [])
    if not isinstance(rules, list) or not 1 <= len(rules) <= MAX_RULES:
        raise ValueError(f"expect must be an array of 1 to {MAX_RULES} rules")
    if not isinstance(probes, list):
        raise ValueError("probes must be an array")
    times = {}
    for i, rule in enumerate(rules):
        check_rule(rule, duration, f"expect[{i}]")
        times.setdefault(rule["path"], set()).add(rule["at"])
    probes = list(probes)
    for index, probe in enumerate(probes):
        if not isinstance(probe, dict) or "every" in probe or not isinstance(probe.get("path"), str):
            continue
        path = probe["path"]
        if path in times and isinstance(probe.get("at", []), list):
            at = probe.get("at", [])
            probes[index] = dict(probe, at=at + sorted(t for t in times.pop(path) if t not in at))
    if len(probes) + len(times) > MAX_PROBES:
        raise ValueError(f"probes and expectation paths together exceed {MAX_PROBES}")
    used = {probe["path"] for probe in probes if isinstance(probe, dict) and isinstance(probe.get("path"), str)}
    aliases, added = {}, []
    for path, at in times.items():
        name = path
        if name in used and ":" not in name:  # Autoload.property is short for /root/Autoload:property.
            node, _, rest = name.partition(".")
            name = "/root/" + node + ":" + rest.replace(".", ":")
        while name in used or (name != path and name in times):
            root = "/root/" if name.startswith("/root/") else ""
            name = root + "./" + name[len(root):]
        used.add(name)
        if name != path:
            aliases[name] = path
        added.append({"path": name, "at": sorted(at)})
    return dict(native, probes=[*probes, *added]), aliases


def restore_paths(run, aliases):
    """Report aliased samples under the path that the plan names."""
    for row in run.get("probes", []) if aliases else []:
        for alias, path in aliases.items():
            if alias in row["values"]:
                value = row["values"].pop(alias)
                row["values"].setdefault(path, value)


def expectation_failure(op, expected, actual, tolerance):
    if isinstance(actual, str) and "<absolute path>" in actual:
        return "redacted"
    if expected is None:
        return None if (actual is None) == (op == "eq") else "mismatch"
    number = _number(expected) and _number(actual)
    if not number and type(expected) is not type(actual):
        return "type"  # Even ne: a value of another type is not evidence.
    if op == "contains":
        passed = expected in actual
    elif op in ORDERED:
        passed = ORDERED[op](actual, expected)
    else:
        same = _close(expected, actual, tolerance) if number else expected == actual
        passed = same == (op == "eq")
    return None if passed else "mismatch"


def evaluate(rules, run, tolerance):
    """Keep results in request order, including positive evidence and failed commands."""
    fps, rows = run.get("physics_fps"), _probes(run) or {}
    results, failures = [], []
    for index, rule in enumerate(rules):
        # Match the player's rounding of sample times to physics ticks.
        frame = rah_run.player_frame(rule["at"], fps) if _count(fps) and fps else None
        if not run.get("ok"):
            # The run diagnostic explains the failure. Don't invent a game defect
            # for every observation the rejected command never made.
            results.append({"frame": frame, "status": "invalid_run"})
            continue
        values = rows[frame]["values"] if frame in rows else {}
        actual = values.get(rule["path"])
        reason = (expectation_failure(rule["op"], rule["value"], actual, tolerance)
                  if rule["path"] in values else "missing")
        result = {"frame": frame, "status": reason or "pass"}
        if reason != "missing":
            result["actual"] = _show(actual)
        results.append(result)
        if reason:
            failures.append({"kind": "expectation_failed", "severity": "error", "index": index,
                             "path": _clean(rule["path"]), "frame": frame, "op": rule["op"],
                             "expected": _show(rule["value"]), "actual": _show(actual), "reason": reason,
                             "guidance": EXPECT_GUIDANCE[reason]})
    return results, failures


def movement_findings(cases, results):
    """Compare simultaneous motion with two perpendicular single actions at the same tick."""
    def positions(result):
        fps = result["physics_fps"]
        start = math.floor(PRESS * fps + 0.5)
        end = math.floor(RELEASE * fps + 0.5)
        rows = {row["frame"]: row["values"] for row in result.get("probes", [])}
        before = rows.get(start, {})
        return {frame: {key: value - before[key] for key, value in values.items()
                        if type(value) in (int, float) and type(before.get(key)) in (int, float)}
                for frame, values in rows.items() if start < frame <= end}

    samples = {(case["kind"], tuple(case["actions"])): positions(result)
               for case, result in zip(cases, results) if result["ok"]}
    idle = samples.get(("idle", ()), {})
    for i, case in enumerate(cases):
        if case["kind"] != "pair" or not results[i]["ok"]:
            continue
        a, b = (samples.get(("single", (action,)), {}) for action in case["actions"])
        pair = positions(results[i])
        for frame in sorted(idle.keys() & a.keys() & b.keys() & pair.keys()):
            for path in idle[frame]:
                if not path.endswith(":position:x"):
                    continue
                axes = [path[:-1] + axis for axis in "xyz" if path[:-1] + axis in idle[frame]]
                if len(axes) < 2 or not all(key in s[frame] for s in (a, b, pair) for key in axes):
                    continue
                x, y, both = ([sample[frame][key] - idle[frame][key] for key in axes]
                              for sample in (a, b, pair))
                u, v, actual = (math.hypot(*vec) for vec in (x, y, both))
                longest = max(u, v)
                if min(u, v) < max(0.001, 0.95 * longest) or actual < 1.3 * longest:
                    continue
                if abs(sum(m * n for m, n in zip(x, y))) > 0.1 * u * v:
                    continue
                yield i, {"kind": "combined_motion", "severity": "warning", "frame": frame,
                          "path": path[:-2], "single_distances": [u, v], "actual": actual,
                          "ratio": actual / longest,
                          "guidance": "Combined movement is faster than either axis. Check the intended speed cap and input normalization."}
                break
            else:
                continue
            break


def paused_input_findings(cases, results, tolerance):
    """A tap entirely inside pause should usually have no effect on resumed play."""
    control = next(((case, run) for case, run in zip(cases, results)
                    if case["name"].startswith("pause:") and run["ok"]), None)
    if not control:
        return
    for i, case in enumerate(cases):
        if not case["name"].startswith("paused_input:") or not results[i]["ok"]:
            continue
        differences = [f for f in diagnose(results[i], control[1], tolerance) if f["kind"] == "probe_divergence"]
        if differences and all(f["t"] > 1.2 for f in differences):
            yield i, {**differences[0], "kind": "paused_input", "severity": "warning",
                      "control": control[0]["name"], "action": case["actions"][-1],
                      "guidance": "A tap during pause changed state after resume. Check whether input should be buffered."}


def retry_transient(args, reference, cases, results, expected):
    """Retry a generated case once when a startup node disappears in normal play."""
    skipped = {}
    for i, case in enumerate(cases):
        run = results[i]
        error = run.get("error", {})
        message = error.get("message", "")
        if not message.startswith("invalid probe: ") or run.get("errors") or run.get("console_errors"):
            continue
        if reference and (expected[i].get("error") != error or expected[i].get("errors")
                          or expected[i].get("console_errors")):
            continue  # Losing a path only in the candidate is itself a regression.
        path = message.removeprefix("invalid probe: ")
        node = path.partition(":")[0]
        probes = case["plan"]["probes"]
        if not any(p["path"] == path for p in probes):
            continue
        kept = [p for p in probes if p["path"].partition(":")[0] != node]
        if reference and not kept:
            continue
        case["plan"] = dict(case["plan"], probes=kept)
        skipped[i] = {"kind": "probe_unavailable", "severity": "warning", "path": path,
                      "count": len(probes) - len(kept),
                      "guidance": "Retried without this node's probes. Check its lifetime and sample before removal."}
    if skipped:
        plans = [cases[i]["plan"] for i in skipped]
        for target, rows in ((args, results), (reference, expected)):
            if target:
                for i, run in zip(skipped, rah_run.execute(target, plans)):
                    rows[i] = run
    return skipped


def read_json(path):
    with path.open("rb") as stream:
        return rah_run.load_request(stream.read(32 * rah_run.MAX_PLAN + 1))


def group_cases(report, ids):
    """Use the saved groups so edits cannot change which cases get replayed."""
    groups = report.get("groups")
    if not isinstance(groups, list) or not groups:
        raise ValueError("no groups in this report")
    selected = set()
    seen = set()
    for group in groups:
        if not isinstance(group, dict):
            raise ValueError("invalid group")
        key, names = group.get("id"), group.get("cases")
        if (not isinstance(key, str) or not key or key in seen or not isinstance(names, list)
                or not names or not all(isinstance(n, str) and n for n in names)):
            raise ValueError("invalid or duplicate group")
        seen.add(key)
        if key in ids:
            selected.update(names)
    if not set(ids) <= seen:
        raise ValueError("unknown group, use an id from the saved report")
    return selected


def select_cases(report, names, compared, tolerance, groups=None):
    """Replay the original inputs and the controls used to judge them."""
    if not isinstance(report, dict) or report.get("compared") is not compared:
        raise ValueError("retest needs the original comparison mode and a valid check report")
    if report.get("tolerance") != tolerance:
        raise ValueError("retest requires the original tolerance")
    rows = report.get("cases")
    if not isinstance(rows, list) or not 1 <= len(rows) <= 32:
        raise ValueError("expected a report with 1 to 32 cases")
    try:
        by_name = {row["name"]: row for row in rows}
        if groups:
            chosen = group_cases(report, groups)
        else:
            chosen = set(names or [row["name"] for row in rows if row["findings"]])
        if not chosen:
            raise ValueError("no previous findings, select a case explicitly or run a full check")
        if (not all(isinstance(n, str) and n for n in by_name)
                or len(by_name) != len(rows) or not chosen <= by_name.keys()):
            raise ValueError("unknown or duplicate case name")
        if not compared:
            for name in list(chosen):
                row = by_name[name]
                if row["kind"] == "pair":
                    chosen.update(["idle", *("single:" + action for action in row["actions"])])
                if name.startswith("paused_input:"):
                    chosen.add("pause:" + "+".join(row["actions"][:-1]))
        if not chosen <= by_name.keys():
            raise ValueError("retest is missing controls")
        cases = []
        for name, row in by_name.items():
            if name not in chosen:
                continue
            if "inputs" in row:
                plan = dict(row["inputs"])
                if "probe_set" in row:
                    index = row["probe_set"]
                    if type(index) is not int or index < 0:
                        raise ValueError("invalid probe set")
                    plan["probes"] = report["probe_sets"][index]
            else:
                plan = row["replay"]
            rah_run.prepare(player_plan(plan)[0])
            if "expectation_count" in row and row["expectation_count"] != len(plan.get("expect", [])):
                raise ValueError("retest is missing original expectations")
            actions = row["actions"]
            if (not isinstance(actions, list) or not all(isinstance(a, str) for a in actions)
                    or row["kind"] == "pair" and len(actions) != 2):
                raise ValueError("invalid case actions")
            cases.append(dict(name=name, kind=row["kind"], actions=actions, plan=plan))
        return cases
    except (KeyError, IndexError, TypeError, AttributeError) as exc:
        raise ValueError("invalid or incomplete retest report") from exc


def adaptive_seeds(cases):
    # Start with controls and one diagonal. Spend the remaining budget on
    # transitions seen in play. Avoid repeating a diagonal speed finding.
    first_pair = next((c for c in cases if c["kind"] == "pair"), None)
    return [c for c in cases if c["kind"] in ("idle", "single") or c is first_pair
            or c["name"].startswith(("pause:", "paused_input:"))]


def followups(cases, seeds, runs, limit, primary, spare):
    room = limit - len(seeds)
    routes = adapt(seeds, runs, room) if room else []

    def key(case):
        return case["plan"]["duration"], case["plan"]["timeline"]

    seen = [key(c) for c in seeds]
    extra, deferred = [], []
    # Keep space for observed movement events before adding threshold neighbors.
    split = 2 if primary else len(routes)
    for case in primary + routes[:split] + spare + routes[split:]:
        if key(case) in seen:
            continue
        seen.append(key(case))
        if len(extra) < room:
            extra.append(case)
        else:
            deferred.append(case["name"])
    skip_pairs = len(extra) < room and any(movement_findings(seeds, runs))
    timelines = [x["plan"]["timeline"] for x in extra]
    rest = [c for c in cases if c not in seeds and not (skip_pairs and c["kind"] == "pair")
            and c["plan"]["timeline"] not in timelines]
    return (extra + rest)[:room], len(extra), deferred


def verification_status(issues, observations):
    """Only trusted, explicit comparisons can establish a gameplay verdict."""
    errors = {f.get("omitted_kind", f["kind"]) if f["kind"] == "findings_omitted" else f["kind"]
              for f in issues if f["severity"] == "error"}
    if errors - {"expectation_failed", "probe_divergence", "probe_missing", "probe_unexpected"}:
        return "inconclusive"
    statuses = {row["status"] for row in observations}
    if statuses - {"pass", "mismatch"}:
        return "inconclusive"
    if errors:
        return "mismatch"
    return "verified" if observations else "unchecked"


def check(args, *, before=None, focus=()):
    report = _run_check(args, before, focus)
    if isinstance(report, dict) and "diagnosis" in report:
        report["diagnosis"]["submission"] = submission(report)
    return report


def _run_check(args, before, focus):
    repair = getattr(args, "repair", None)
    if repair:
        before = read_json(repair)
    if before is None and not repair:
        return _check(args)
    if (args.reference or args.case or getattr(args, "group", None) or args.plans_only
            or args.adaptive or getattr(args, "learn", False) or args.retest):
        raise ValueError("repair requires a complete expectation report without selectors or a reference")
    if (not isinstance(before, dict) or before.get("not_rerun", []) != [] or not before.get("cases")
            or not isinstance(before["cases"], list) or before.get("case_count") != len(before["cases"])
            or not all(isinstance(row, dict) and isinstance(row.get("name"), str)
                       and row.get("verification") in ("verified", "mismatch", "inconclusive")
                       for row in before["cases"])):
        raise ValueError("repair requires the full original verification report")
    # Keep the original evidence across edits, including when a new regression
    # becomes the next failure to replay.
    selected = set(focus) | {row["name"] for row in before["cases"] if row["verification"] != "verified"}
    if not selected:
        raise ValueError("repair requires a previous failed or inconclusive case")
    after = _check(args, before, selected)
    after["repair"] = repair_report(before, after)
    if repair:
        after["ok"] = after["ok"] and after["repair"]["verified"]
    return after


def _check(args, before=None, selected=None):
    verify = getattr(args, "verify", False)
    learn = getattr(args, "learn", False)
    if learn and (verify or args.plans_only or args.reference or args.retest):
        raise ValueError("--learn takes the trusted --project alone, optionally with --plans or --adaptive")
    if verify and (args.plans_only or not (args.plans or args.retest or before)):
        raise ValueError("--verify requires --plans or --retest and cannot be used with --plans-only")
    reference = None
    if args.reference:
        reference = copy(args)
        reference.project = args.reference
        if reference.project.resolve() == args.project.resolve():
            raise ValueError("use a different reference project")
    if args.adaptive and (args.plans or args.plans_only or args.retest):
        raise ValueError("adaptive checks need live generation")
    if args.case and not args.retest:
        raise ValueError("--case requires --retest")
    groups = getattr(args, "group", None)
    if groups and (not args.retest or args.case):
        raise ValueError("--group requires --retest and cannot be combined with --case")
    def discover():
        return rah_run.execute(reference or args, {"duration": 0.1, "discover": True})

    def validate(batch):
        _, hz = rah_run.preflight(args.project, batch)
        if reference:
            _, baseline_hz = rah_run.preflight(reference.project, batch)
            if hz != baseline_hz:
                raise ValueError("tick timelines require matching physics rates. Use t in seconds.")
        return hz

    scope = {}
    if before:
        verify = True
        names = [row["name"] for row in before["cases"]]
        cases = select_cases(before, names, False, args.tolerance)
        catalog = {}
    elif args.retest:
        prior = read_json(args.retest)
        cases = select_cases(prior, args.case, bool(reference), args.tolerance, groups)
        earlier = prior.get("not_rerun", [])
        if not isinstance(earlier, list) or not all(isinstance(n, str) for n in earlier):
            raise ValueError("invalid previous retest coverage")
        selected = {case["name"] for case in cases}
        scope["not_rerun"] = earlier + [row["name"] for row in prior["cases"] if row["name"] not in selected]
        catalog = {k: prior[k] for k in ("actions", "paths", "scripts") if k in prior}
        catalog["truncated"] = prior.get("catalog_truncated", False)
    elif args.plans:
        plans = read_json(args.plans)
        if not isinstance(plans, list) or not 1 <= len(plans) <= 32:
            raise ValueError("expected an array of 1 to 32 plans")
        native = []
        for i, plan in enumerate(plans):
            try:
                if learn and isinstance(plan, dict) and "expect" in plan:
                    raise ValueError("--learn needs plans without existing expectations")
                native.append(player_plan(plan)[0])
            except ValueError as exc:
                raise ValueError(f"plan-{i}: {exc}") from exc
        validate(native)
        if learn and any("probes" not in plan for plan in plans):
            discovery = discover()
            paths = discovery.get("catalog", {}).get("paths")
            if not discovery["ok"] or not paths:
                raise ValueError("--learn needs observable properties or explicit probes")
            for plan in plans:
                if "probes" not in plan:
                    duration = plan.get("duration", 5)
                    # Keep fractional midpoints stable across the engine's JSON
                    # parser and Python when an input lands on half a tick.
                    times = [round(duration * i / 8, 9) for i in range(8)] + [duration]
                    plan["probes"] = [{"path": path, "at": times} for path in paths]
        cases = [{"name": f"plan-{i}", "plan": plan, "kind": "custom", "actions": []}
                 for i, plan in enumerate(plans)]
        catalog = {}
    else:
        discovery = discover()
        catalog = discovery.get("catalog")
        if not discovery["ok"] or not catalog:
            return {"ok": False, "stage": "discovery", "findings": diagnose(discovery) or [
                {"severity": "error", "kind": "no_catalog", "guidance": "Use a RAH build with discovery support."}]}
        cases = generate(catalog["actions"], catalog["paths"], args.limit)
    if before or args.retest:
        hz = validate([player_plan(case["plan"])[0] for case in cases])
        if hz:
            rates = {row["name"]: row.get("physics_fps") for row in (before or prior)["cases"]}
            for case in cases:
                if any("tick" in e for e in case["plan"].get("timeline", [])) and rates[case["name"]] != hz:
                    raise ValueError("tick replay requires the original physics rate. Record a new baseline.")
    if verify:
        for case in cases:
            if "expect" not in case["plan"]:
                raise ValueError(f"--verify requires expect rules for every case, missing in {_clean(case['name'])}")
    if args.plans_only:
        return [case["plan"] for case in cases]

    plans, results, expected, skipped = [], [], [], {}

    def play(group):
        # Save the original schedule before a retry drops unavailable probes.
        batch = [case["plan"] for case in group]
        sent, aliases = map(list, zip(*map(player_plan, batch)))
        baseline = rah_run.execute(reference, sent) if reference else [None] * len(batch)
        actual = rah_run.execute(args, sent)
        if len(actual) != len(batch) or len(baseline) != len(batch):
            raise ValueError("incomplete batch: expected one result per plan")
        for names, *runs in zip(aliases, baseline, actual):
            for run in runs:
                if run:
                    restore_paths(run, names)
        if not learn and not args.plans and not args.retest and not before:
            warnings = retry_transient(args, reference, group, actual, baseline)
            skipped.update({len(plans) + i: warning for i, warning in warnings.items()})
        plans.extend(batch)
        expected.extend(baseline)
        results.extend(actual)

    adapted = 0
    if before:
        first = [c for c in cases if c["name"] in selected]
        rest = [c for c in cases if c["name"] not in selected]
        scope["focused_cases"] = [c["name"] for c in first]
        play(first)
        # Keep successful observations from this edit. Never reuse a pass
        # from a previous edit or run the focused batch twice.
        cases = first
        if rest and all(run["ok"] and not evaluate(plan["expect"], run, args.tolerance)[1]
                        and not any(f["severity"] == "error" for f in diagnose(run))
                        for plan, run in zip(plans, results)):
            play(rest)
            cases = first + rest
            rest = []
        scope["not_rerun"] = [c["name"] for c in rest]
    elif args.adaptive:
        seeds = adaptive_seeds(cases)
        play(seeds)
        runs = expected if reference else results
        primary, spare, axis = [], [], None
        if len(seeds) < args.limit:
            primary, spare, axis = expand((reference or args).project, catalog, seeds, runs)
        follow, adapted, deferred = followups(cases, seeds, runs, args.limit, primary, spare)
        if follow:
            play(follow)
        cases = seeds + follow
        if not learn:
            scope["coverage"] = {"scheduled": [c["name"] for c in follow[:adapted]], "deferred": deferred,
                                 "ranges": range_observations(axis, cases, runs)}
    else:
        play(cases)
    if learn:
        from rah_rules import generate_rules

        # Freeze the inputs chosen by the first run. Never rediscover on the
        # second pass or silently swap in a different set of observations.
        repeated = rah_run.execute(args, plans)
        return generate_rules(plans, results, repeated, args.tolerance)
    findings = [diagnose(run, baseline, args.tolerance) for run, baseline in zip(results, expected)]
    for i, warning in skipped.items():
        findings[i].append(warning)
    if not reference:
        for i, hint in movement_findings(cases, results):
            findings[i].append(hint)
        for i, hint in paused_input_findings(cases, results, args.tolerance):
            findings[i].append(hint)
    summary, probe_sets = [], []
    counts = dict(verified=0, mismatch=0, inconclusive=0, unchecked=0)
    for i, (case, plan, issues) in enumerate(zip(cases, plans, findings)):
        item = {"name": case["name"], "findings": issues, "kind": case["kind"], "actions": case["actions"]}
        if results[i].get("physics_fps"):
            item["physics_fps"] = results[i]["physics_fps"]
        if "expect" in plan:
            observations, failures = evaluate(plan["expect"], results[i], args.tolerance)
            item.update(expectation_count=len(observations), expectation_results=observations,
                        expectation_failures=len(failures))
            issues.extend(failures)
            issues.sort(key=lambda f: f["severity"] != "error")
        elif any(f["kind"] == "probe_divergence" for f in issues):
            # Keep nearby scalar context even for a comparison without explicit rules.
            # These are observations only. Comparison stops at the first difference per path.
            paths = {f["path"] for f in issues if f["kind"] == "probe_divergence"}
            frames = {f["frame"] for f in issues if f["kind"] == "probe_divergence"}
            last_frame = max(frames)
            samples = (
                dict(frame=frame, path=_clean(path), actual=_show(value), status="observed")
                for frame, row in (_probes(results[i]) or {}).items() if frame <= last_frame
                for path, value in row["values"].items() if (path in paths or frame in frames)
                and (type(value) in (bool, int, float) or value is None)
            )
            item["observations"] = list(islice(samples, MAX_RULES))
        status = verification_status(issues, item.get("expectation_results", []))
        item["verification"] = status
        counts[status] += 1
        for issue in issues:
            node = issue.get("path", "").partition(":")[0]
            script = catalog.get("scripts", {}).get(node)
            if script:
                issue["script"] = script
        if issues:
            item["replay"] = case["plan"]
        if not issues or case["plan"] != plan:
            # Share the probe schedule across cases. Keep the original probes
            # for retests even when transient nodes forced a reduced retry.
            if "probes" in plan:
                probes = plan["probes"]
                if probes not in probe_sets:
                    probe_sets.append(probes)
                item["probe_set"] = probe_sets.index(probes)
            item["inputs"] = {k: v for k, v in plan.items() if k != "probes"}
        summary.append(item)
    errors = sum(any(f["severity"] == "error" for f in row) for row in findings)
    warnings = sum(any(f["severity"] == "warning" for f in row) for row in findings)
    differences = sum(any(f["kind"] in ("probe_divergence", "probe_missing", "probe_unexpected")
                          for f in row) for row in findings)
    ok = errors == 0 and (not verify or counts["verified"] == len(cases))
    provenance = {}
    locations = locate(args.project, summary, catalog.get("scripts", {}), provenance=provenance) if any(findings) else {}
    grouped = group_findings(summary, locations)
    causes = probable_causes(summary, grouped)
    brief = brief_report(summary, causes, grouped, counts, scope.get("not_rerun", []))
    diagnosis = dict(brief=brief, causes=causes, **provenance, **consolidated_diagnosis(summary, grouped))
    return {"ok": ok, "verification": counts, "compared": bool(reference), "case_count": len(cases),
            **scope, "diagnosis": diagnosis, "groups": grouped,
            "tolerance": args.tolerance, "probe_sets": probe_sets, "adaptive_cases": adapted,
            "retest": bool(args.retest or before), "batched_cases": sum("batch_index" in run for run in results),
            "error_cases": errors, "warning_cases": warnings, "difference_cases": differences, "cases": summary,
            "actions": catalog.get("actions", []), "paths": catalog.get("paths", []),
            "scripts": catalog.get("scripts", {}),
            "catalog_truncated": catalog.get("truncated", False)}


def project_stamp(project):
    """Track saves, replacements, additions and removals in the copied project."""
    def fail(error):
        raise error

    stamp = {}
    for folder, dirs, files in os.walk(project, onerror=fail):
        skip = rah_run.copy_filter(folder, dirs + files)
        if Path(folder) == project / ".godot":
            skip.add("editor")
        dirs[:] = [d for d in dirs if d not in skip]
        for name in files:
            if name not in skip:
                path = Path(folder) / name
                info = path.stat()
                stamp[path] = (info.st_ino, info.st_size, info.st_mtime_ns)
    return stamp


def emit(report):
    print(json.dumps(report, allow_nan=False, separators=(",", ":")), flush=True)


def watch(args):
    """Freeze the initial rules, then repeat on settled edits until green or timeout."""
    if not (1 <= args.watch <= 900 and args.plans and args.verify and not args.reference):
        raise ValueError("--watch needs 1..900 seconds and --verify --plans without a reference")
    args.project = args.project.resolve(strict=True)
    stamp = project_stamp(args.project)
    before = check(args)
    if project_stamp(args.project) != stamp:
        raise ValueError("project changed during initial verification, restart the check")
    emit(before)
    if before["ok"]:
        return 0
    focus = set()
    deadline = time.monotonic() + args.watch

    def snapshot():
        try:
            return project_stamp(args.project)
        except FileNotFoundError:
            return None  # An editor may be replacing a file during the scan.

    while time.monotonic() < deadline:
        time.sleep(0.25)
        current = snapshot()
        if current is None or current == stamp or not (args.project / "project.godot").is_file():
            continue
        time.sleep(0.25)
        if time.monotonic() >= deadline or snapshot() != current:
            continue
        try:
            after = check(args, before=before, focus=focus)
        except (OSError, ValueError):
            if snapshot() != current:
                continue
            raise
        if snapshot() != current:
            continue  # Discard observations straddling another save.
        stamp = current
        emit(after)
        if after["ok"]:
            return 0
        focus.update(row["name"] for row in after["cases"] if row["verification"] != "verified")
    emit(rah_run.failure("watch_timeout", "no verified repair before the wait expired"))
    return 1


def saved_report(path):
    report = read_json(path)
    if (not isinstance(report, dict) or type(report.get("ok")) is not bool
            or not isinstance(report.get("cases"), list) or not report["cases"]
            or report.get("case_count") != len(report["cases"])
            or not isinstance(report.get("groups"), list)
            or not isinstance(report.get("diagnosis"), dict)
            or not isinstance(report["diagnosis"].get("causes"), list)):
        raise ValueError("--report requires a complete check report")
    counts = dict(verified=0, mismatch=0, inconclusive=0, unchecked=0)
    errors = 0
    for case in report["cases"]:
        results = case.get("expectation_results", [])
        failures = [(i, r["status"]) for i, r in enumerate(results) if r["status"] not in ("pass", "invalid_run")]
        if (len(results) != len(_rules(case)) or len(results) != case.get("expectation_count", 0)
                or len(failures) != case.get("expectation_failures", 0)
                or failures != [(f["index"], f["reason"]) for f in case["findings"] if f["kind"] == "expectation_failed"]
                or any("actual" not in r for r in results if r["status"] in ("pass", "mismatch"))):
            raise ValueError("inconsistent rule evidence")
        status = verification_status(case["findings"], results)
        if case["verification"] != status:
            raise ValueError("inconsistent case verdict")
        counts[status] += 1
        errors += any(f["severity"] == "error" for f in case["findings"])
    if (counts != report["verification"] or errors != report["error_cases"]
            or report["ok"] and (errors or counts["inconclusive"])):
        raise ValueError("inconsistent check report")
    if "repair" in report:
        repair = report["repair"]
        verified = (bool(repair["fixed"]) and counts["verified"] == report["case_count"]
                    and not any(repair[k] for k in ("remaining", "regressions", "untested", "inconclusive")))
        if repair["verified"] is not verified or report["ok"] is not verified:
            raise ValueError("inconsistent repair verdict")
    groups = {g["id"]: g for g in report["groups"]}
    causes = report["diagnosis"]["causes"]
    findings = Counter((c["name"], i) for c in report["cases"] for i in range(len(c["findings"])))
    members = Counter((name, i) for g in groups.values() for name, indexes in g["members"].items() for i in indexes)
    if (len(groups) != len(report["groups"]) or findings != members
            or Counter(gid for c in causes for gid in c["groups"]) != Counter(groups.keys())
            or any(not any(groups[gid]["first"] == c["first"] for gid in c["groups"]) for c in causes)):
        raise ValueError("inconsistent finding groups")
    return report


def render_depth(args, report):
    from rah_context import source_context
    sites = (any(cause.get("sites") for cause in report["diagnosis"]["causes"])
             or any(g.get("input_handler") for g in report["groups"]))
    context = {}
    note = ""
    if sites and not args.project:
        note = "Supply --project to include matching source excerpts."
    elif sites:
        key = report["diagnosis"].get("source_key")
        if key:
            context = source_context(args.project, report, expected_key=key)
        if not context:
            note = "Source unavailable, changed or unverified. Excerpts omitted."
    text = deep(report, context) + ("\n\n" + note if note else "")
    if args.report:
        return text
    data = json.dumps(report, allow_nan=False, separators=(",", ":")).encode()
    if len(data) > 32 * rah_run.MAX_PLAN:
        raise ValueError("check report exceeds 32 MiB, reduce the case count")
    with tempfile.NamedTemporaryFile(dir=args.work_root, prefix="rah-check-", suffix=".json", delete=False) as saved:
        saved.write(data)
    return text + "\n\nEvidence in work root: " + Path(saved.name).name


def main():
    parser = rah_run.runner_parser(__doc__, require_paths=False)
    output = parser.add_mutually_exclusive_group()
    output.add_argument("--deep", action="store_true", help="show detailed Markdown and save replay JSON (terminal default)")
    output.add_argument("--json", action="store_true", help="print the full check JSON (pipe default)")
    output.add_argument("--brief", action="store_true", help="print only the concise evidence report as text")
    output.add_argument("--submission", action="store_true", help="print the completed QA report as Markdown")
    parser.add_argument("--learn", action="store_true",
                        help="run a trusted project twice and emit plans with stable expectations for --verify")
    parser.add_argument("--verify", action="store_true",
                        help="require explicit expectations in every plan or selected retest and verify them all")
    parser.add_argument("--watch", type=int, metavar="SECONDS",
                        help="with --verify --plans, recheck on saves and emit one JSON report per edit")
    parser.add_argument("--reference", type=Path, help="known-good project to run the same plans against")
    parser.add_argument("--tolerance", type=float, default=1e-5, help="absolute numeric tolerance")
    parser.add_argument("--plans-only", action="store_true", help="emit the plan array after discovery")
    parser.add_argument("--adaptive", action="store_true", help="choose follow-up inputs from observed state changes")
    select = parser.add_mutually_exclusive_group()
    select.add_argument("--case", action="append", help="select a prior case by name (repeatable)")
    select.add_argument("--group", action="append", help="retest a saved finding group and its controls (repeatable)")
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--report", type=Path, help="explain saved JSON without running the player")
    source.add_argument("--limit", type=int, default=16, help="maximum generated cases (1 to 32)")
    source.add_argument("--plans", type=Path,
                        help="use an existing JSON plan array, with optional expect rules, instead of discovery")
    source.add_argument("--retest", type=Path, help="rerun previous findings and their controls from a check report")
    source.add_argument("--repair", type=Path, metavar="BEFORE",
                        help="verify a repair against a full failing expectation report, failures first")
    args = parser.parse_args()
    try:
        single = not (args.learn or args.plans_only or args.watch is not None)
        option = next(("--" + name for name in ("deep", "brief", "submission") if getattr(args, name)), None)
        if option and not single:
            raise ValueError(f"{option} requires a single check, without --learn, --plans-only or --watch")
        if args.report:
            if (not single or args.reference or args.verify or args.adaptive or args.case or args.group
                    or args.brief or args.submission or args.json):
                raise ValueError("--report reads a saved check without running new cases or changing the output format")
            try:
                report = saved_report(args.report)
                print(render_depth(args, report))
                return int(not report["ok"])
            except (KeyError, TypeError, IndexError, AttributeError, OverflowError):
                raise ValueError("invalid saved check report") from None
        if not args.project or not args.work_root:
            raise ValueError("a live check requires --project and --work-root")
        detailed = args.deep or (single and not option and not args.json and sys.stdout.isatty())
        if detailed and not (args.plans or args.retest or args.repair):
            args.adaptive = True
        if not 1 <= args.timeout <= 900 or not 1 <= args.limit <= 32:
            raise ValueError("timeout must be 1..900 seconds and limit 1..32")
        if not math.isfinite(args.tolerance) or args.tolerance < 0:
            raise ValueError("tolerance must be finite and nonnegative")
        if args.watch is not None:
            return watch(args)
        if args.repair:
            args.project = args.project.resolve(strict=True)
            stamp = project_stamp(args.project)
        report = check(args)
        if args.repair and stamp != project_stamp(args.project):
            raise ValueError("project changed during repair verification, repeat on a stable project")
        if detailed and "diagnosis" in report:
            print(render_depth(args, report))
            return int(not report["ok"])
    except (ValueError, RecursionError) as exc:
        report = rah_run.bad_argument(exc)
    except OSError:
        report = rah_run.failure("io", "check project, RAH executable, work directory and plan file")
    if args.submission and "diagnosis" in report:
        print(report["diagnosis"]["submission"])
    elif args.brief and "diagnosis" in report:
        print(report["diagnosis"]["brief"])
        if "repair" in report:
            print(report["repair"]["text"].splitlines()[0])
    else:
        emit(report)
    return 0 if isinstance(report, list) or report["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
