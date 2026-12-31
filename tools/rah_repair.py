"""Compare a frozen expectation check with its full or selected rerun."""

import json

from rah_diagnose import _clean, _show


def _cases(report):
    rows = {}
    for case in report.get("cases", []):
        name = case["name"]
        rows[name] = case if name not in rows else {}
    return rows


def _rules(case):
    return case.get("inputs", case.get("replay", {})).get("expect", [])


def _verdict(case):
    """A case verdict alone cannot establish that every rule was observed."""
    rules = _rules(case)
    results = case.get("expectation_results")
    if (not rules or not isinstance(results, list)
            or len(rules) != case.get("expectation_count") or len(results) != len(rules)):
        return None
    failures = 0
    for result in results:
        if (not isinstance(result, dict) or result.get("status") not in ("pass", "mismatch")
                or type(result.get("frame")) is not int or result["frame"] < 0 or "actual" not in result):
            return None
        failures += result["status"] == "mismatch"
    verdict = "mismatch" if failures else "verified"
    if case.get("verification") != verdict or case.get("expectation_failures") != failures:
        return None
    findings = case.get("findings")
    if not isinstance(findings, list) or not all(isinstance(f, dict) for f in findings):
        return None
    if any(f.get("severity") == "error" and (not failures or f.get("kind") != "expectation_failed")
           for f in findings):
        return None
    return verdict


def _sample(case, index):
    results = case.get("expectation_results")
    if isinstance(results, list) and index < len(results) and isinstance(results[index], dict):
        return {k: _show(results[index][k]) for k in ("frame", "status", "actual") if k in results[index]}
    return None


def _describe(sample):
    if not sample:
        return "no sample"
    value = json.dumps(sample["actual"], ensure_ascii=False) if "actual" in sample else sample.get("status")
    return f"{value} at frame {sample['frame']}" if sample.get("frame") is not None else str(value)


def repair_report(before, after):
    """Match cases by name and observations by position in the frozen rule list."""
    original, rerun = _cases(before), _cases(after)
    categories = dict(fixed=[], remaining=[], regressions=[], untested=[], inconclusive=[])
    evidence = []
    omitted = dict.fromkeys(before.get("not_rerun", []) + after.get("not_rerun", []))
    comparable = (before.get("compared") is False and after.get("compared") is False
                  and before.get("tolerance") == after.get("tolerance"))
    for name, old in original.items():
        new = {} if name in omitted else rerun.get(name, {})
        rules = _rules(old)
        # JSON distinguishes boolean and numeric targets even when Python compares them equal.
        same = comparable and json.dumps(rules, sort_keys=True) == json.dumps(_rules(new), sort_keys=True)
        prior, current = _verdict(old), _verdict(new) if same else None
        if name not in rerun or name in omitted:
            categories["untested"].append(name)
        elif (not prior or not current or any(a["frame"] != b["frame"] for a, b in
                                             zip(old["expectation_results"], new["expectation_results"]))):
            categories["inconclusive"].append(name)
        elif prior == "mismatch":
            categories["fixed" if current == "verified" else "remaining"].append(name)
        elif current == "mismatch":
            categories["regressions"].append(name)

        # Keep a second pair when a different rule now fails in the same case.
        indices = []
        for case, verdict in ((old, prior), (new, current)):
            if verdict == "mismatch":
                index = next(i for i, r in enumerate(case["expectation_results"]) if r["status"] == "mismatch")
                if index not in indices:
                    indices.append(index)
        for index in indices:
            rule = rules[index]
            evidence.append(dict(case=name, index=index, path=_clean(rule["path"]), at=rule["at"],
                                 op=rule["op"], expected=_show(rule["value"]), before=_sample(old, index),
                                 after=_sample(new, index) if same else None))

    categories["inconclusive"].extend(name for name in rerun if name not in original)
    categories["untested"].extend(name for name in omitted if name not in original)
    clean = dict(verified=len(original), mismatch=0, inconclusive=0, unchecked=0)
    verified = (bool(categories["fixed"]) and before.get("case_count") == len(original)
                and after.get("case_count") == len(rerun) and after.get("ok") is True
                and after.get("error_cases") == 0 and after.get("verification") == clean
                and not any(names for key, names in categories.items() if key != "fixed"))
    verdict = "Repair verified" if verified else "Repair not verified"
    lines = [f"{verdict} | {after['verification']['verified']}/{len(original)} cases passed on replay"]
    lines.extend(f"{key.capitalize()} | {', '.join(map(_clean, names))}" for key, names in categories.items() if names)
    for item in evidence:
        lines.append(f"{_clean(item['case'])} {item['path']} {item['op']} {json.dumps(item['expected'])} | "
                     f"{_describe(item['before'])} -> {_describe(item['after'])}")
    return dict(verified=verified, text="\n".join(lines), evidence=evidence, **categories)
