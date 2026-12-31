"""Turn one rah_run result into bounded findings, optionally against a trusted reference run."""

from __future__ import annotations

import json
import math
import re

MAX_PER_KIND = 20
MAX_TEXT = 500
MAX_DEPTH = 64
CLOCK_TOLERANCE = 1e-5
MARKER = re.compile(r"^(?:SCRIPT ERROR|ERROR|WARNING):\s*")
# Over-redacts on purpose: a path may contain spaces, quotes and parentheses.
# Absolute node paths under /root/ are kept because they locate the fault.
MACHINE_PATH = re.compile(
    r"(?:file:/+|(?<![^\W_])[A-Za-z]:[\\/]|\\\\(?=[\w.?-])|\\{4}(?=[\w.?-])|(?<![:\w/])//(?=[\w.-]+/)"
    r"|(?<![\w/.])/(?!root/)[\w.-]+/)[^\"<>|\r\n]*", re.I)
NUMBER = re.compile(r"(?<![\w.])[+-]?(?:\d+\.?\d*|\.\d+)(?:e[+-]?\d+)?(?![\w.])", re.I)
NON_FINITE = re.compile(r"(?<![\w.])[+-]?(?:nan|inf)(?!\w)", re.I)
# Engine values encoded as {"type", "text"} whose text is made of numbers.
NUMERIC_TYPES = {"float", "Vector2", "Vector2i", "Vector3", "Vector3i", "Vector4", "Vector4i", "Rect2", "Rect2i",
                 "AABB", "Plane", "Quaternion", "Basis", "Transform2D", "Transform3D", "Projection", "Color"}
RUN_GUIDANCE = {
    "timeout": "Look for an endless loop or a blocking call, then retry with a shorter duration or a larger timeout.",
    "incomplete": "The player stopped before its final record. Look for a crash or a forced exit during startup or play.",
    "output_limit": "Remove repeated prints or errors, or request fewer probes, then rerun.",
    "bad_argument": "Correct the plan field, probe path or project named in the message, then rerun.",
    "io": "Check the executable, project and work directory, then rerun.",
}


def _clean(value):
    text = value if isinstance(value, str) else str(value)
    text = MACHINE_PATH.sub("<path>", text[:MAX_TEXT * 8]).strip()
    return text if len(text) <= MAX_TEXT else text[:MAX_TEXT - 3] + "..."


def _show(value):
    if value is None or isinstance(value, (bool, int)) or isinstance(value, float) and math.isfinite(value):
        return value
    if isinstance(value, (dict, list)):
        return _clean(json.dumps(value, ensure_ascii=False, separators=(",", ":")))
    return _clean(value)


def _finding(kind, severity, guidance, **details):
    return {"kind": kind, "severity": severity,
            **{key: value for key, value in details.items() if value is not None}, "guidance": guidance}


def _count(value):
    return type(value) is int and 0 <= value < 1 << 63


def _number(value):
    return type(value) in (int, float)


def _close(expected, actual, tolerance):
    try:
        return expected == actual or abs(expected - actual) <= tolerance
    except OverflowError:
        return False


def _location(row):
    """Prefer the script frame: the top-level line can belong to engine source."""
    stack = row.get("stack")
    for item in [*(stack if isinstance(stack, list) else []), row]:
        if isinstance(item, dict) and isinstance(item.get("file"), str) and item["file"].startswith(("res://", "user://")):
            line = item.get("line")
            return _clean(item["file"]), line if _count(line) and line else None
    return None, None


def _diagnostics(result, key, malformed):
    warning = key == "warnings"
    kind = "runtime_warning" if warning else "runtime_error"
    guidance = ("Check whether this warning explains a failed check, then fix its cause." if warning else
                "Fix the first error first, then rerun the same plan. Later errors may be consequences.")
    groups, structured = {}, set()

    def add(message, file=None, line=None, frame=None):
        group = groups.setdefault((message, file, line), dict(message=message, file=file, line=line, frame=frame, count=0))
        group["count"] += 1

    rows = result.get(key)
    if not isinstance(rows, list):
        malformed.append(key)
        rows = []
    for row in rows:
        if not isinstance(row, dict) or not isinstance(row.get("message"), str):
            malformed.append(key)
            continue
        structured.add(_clean(row["message"].split("\n", 1)[0]))
        add(_clean(row["message"]), *_location(row), row["frame"] if _count(row.get("frame")) else None)
    lines = result.get("console_" + key, [])
    if not isinstance(lines, list):
        malformed.append("console_" + key)
        lines = []
    for text in lines:
        if not isinstance(text, str):
            malformed.append("console_" + key)
            continue
        message = _clean(MARKER.sub("", text))
        if message not in structured:
            add(message)
    return [_finding(kind, "warning" if warning else "error", guidance, **group) for group in groups.values()]


def _termination(result):
    code = result.get("exit_code")
    code = code if type(code) is int else None
    error = result.get("error")
    if error:
        error = error if isinstance(error, dict) else {"message": error}
        details = error.get("details") if isinstance(error.get("details"), dict) else {}
        name = _clean(error.get("code") or details.get("code") or "unknown")
        guidance = details.get("guidance") or RUN_GUIDANCE.get(name, "Correct the reported problem, then rerun before trusting this result.")
        return [_finding("timeout" if name == "timeout" else "invalid_run", "error",
                         _clean(guidance), argument=_clean(details["argument"]) if details.get("argument") else None,
                         code=name, message=_clean(error.get("message", "run failed")), exit_code=code)]
    ended = result.get("ended_by")
    if ended == "until":
        return [_finding("early_exit", "warning", "The until condition ended the run. Remove it to cover the full duration.",
                         ended_by=ended, expected="duration", exit_code=code)]
    if ended != "duration":
        return [_finding("early_exit", "error", "Find what quit the game before the planned duration, then rerun.",
                         ended_by=_clean(ended) if ended is not None else "missing", expected="duration",
                         frames=result["frames"] if _count(result.get("frames")) else None, exit_code=code)]
    if code != 0:
        return [_finding("exit_code", "error", "The run finished but the process failed. Check shutdown and cleanup code.",
                         expected=0, actual=code if code is not None else "missing")]
    return []


def _flags(value, depth=0):
    """Find truncated and non-finite parts of an encoded probe value."""
    if depth > MAX_DEPTH:
        return {"truncated"}
    if isinstance(value, float):
        return set() if math.isfinite(value) else {"non_finite"}
    if isinstance(value, list):
        return set().union(*(_flags(item, depth + 1) for item in value))
    if isinstance(value, dict):
        if isinstance(value.get("type"), str):
            if value.get("truncated") is True:
                return {"truncated"}
            if value["type"] in NUMERIC_TYPES and isinstance(value.get("text"), str):
                return {"non_finite"} if NON_FINITE.search(value["text"]) else set()
        return set().union(*(_flags(item, depth + 1) for item in value.values()))
    return set()


def _probes(result):
    """Return validated rows by frame, or None when the evidence is malformed."""
    rows = result.get("probes")
    frames, fps = result.get("frames"), result.get("physics_fps")
    if not isinstance(rows, list):
        return None
    probes = {}
    for row in rows:
        if (not isinstance(row, dict) or not _count(row.get("frame")) or row["frame"] in probes
                or not _number(row.get("t")) or not 0 <= row["t"] < math.inf or not isinstance(row.get("values"), dict)
                or any(not isinstance(path, str) for path in row["values"])
                or _count(frames) and row["frame"] > frames
                or _count(fps) and fps and not _close(row["frame"] / fps, row["t"], CLOCK_TOLERANCE)):
            return None
        probes[row["frame"]] = row
    return dict(sorted(probes.items()))


def _inspect(result):
    """Diagnose one run and return its findings with its usable probes."""
    if not isinstance(result, dict):
        return [_finding("invalid_run", "error", "Pass one result object from rah_run.", message="expected a result object")], None
    findings = _termination(result)
    if result.get("error") and "probes" not in result:
        return findings, None  # The runner failed before it could decode a run.
    malformed = []
    findings += _diagnostics(result, "errors", malformed)
    calls = result.get("calls", [])
    if not isinstance(calls, list):
        malformed.append("calls")
        calls = []
    for row in calls:
        if not isinstance(row, dict):
            malformed.append("calls")
        elif row.get("error"):
            error = row["error"]
            message = error.get("message", "call failed") if isinstance(error, dict) else error
            findings.append(_finding(
                "call_error", "error", "Fix the game tool handler or its arguments, then rerun the same timeline.",
                tool=_clean(row.get("tool", "unknown")), message=_clean(message),
                frame=row["frame"] if _count(row.get("frame")) else None))
    cut = [key for key in ("truncated", "encoder_truncated") if result.get(key)]
    if cut:
        findings.append(_finding("truncated", "error", "Reduce probes, samples or repeated errors, then rerun. Evidence is missing.",
                                 fields=cut))
    if not result.get("error"):
        malformed += [key for key in ("frames", "physics_fps") if not _count(result.get(key)) or not result[key]]
    probes = _probes(result)
    if probes is None:
        malformed.append("probes")
    if malformed:
        findings.append(_finding("invalid_data", "error", "Rerun the plan. Do not trust checks that use these fields.",
                                 fields=sorted(set(malformed))))
    seen = set()
    for frame, row in (probes or {}).items():
        for path, value in row["values"].items():
            for flag in sorted(_flags(value)):
                if (path, flag) not in seen:
                    seen.add((path, flag))
                    findings.append(_finding(
                        flag + "_probe", "warning",
                        "Probe a smaller property. This value was cut." if flag == "truncated" else
                        "Check for division by zero or an invalid transform before this frame, unless infinity is intended.",
                        path=_clean(path), frame=frame, t=row["t"], actual=_show(value)))
    findings += _diagnostics(result, "warnings", late := [])
    if late:
        findings.append(_finding("invalid_data", "error", "Rerun the plan. Do not trust checks that use these fields.",
                                 fields=sorted(set(late))))
    if result.get("ok") is not True and not any(item["severity"] == "error" for item in findings):
        findings.append(_finding("invalid_run", "error", "Inspect the raw result. The runner did not mark this run as passed.",
                                 message="run is not marked ok"))
    return findings, probes


def _difference(expected, actual, tolerance, where="", depth=0):
    """Return the first differing part as (where, expected, actual), or None."""
    different = (where, expected, actual)
    if depth > MAX_DEPTH:
        return different
    if _number(expected) and _number(actual):
        return None if _close(expected, actual, tolerance) else different
    if type(expected) is not type(actual):
        return different
    if isinstance(expected, list):
        if len(expected) != len(actual):
            return different
        pairs = [(f"[{index}]", *pair) for index, pair in enumerate(zip(expected, actual))]
    elif isinstance(expected, dict):
        if expected.keys() != actual.keys():
            return different
        kind = expected.get("type")
        if (isinstance(kind, str) and kind in NUMERIC_TYPES and kind == actual["type"]
                and isinstance(expected.get("text"), str) and isinstance(actual["text"], str)):
            old, new = expected["text"], actual["text"]
            same = NUMBER.sub("#", old) == NUMBER.sub("#", new) and all(
                _close(float(a), float(b), tolerance) for a, b in zip(NUMBER.findall(old), NUMBER.findall(new)))
            return None if same else different
        pairs = [(f"[{json.dumps(key, ensure_ascii=False)}]", expected[key], actual[key]) for key in expected]
    else:
        return None if expected == actual else different
    for part, old, new in pairs:
        found = _difference(old, new, tolerance, where + part, depth + 1)
        if found:
            return found
    return None


def _compare(reference, probes, tolerance):
    findings, done = [], set()
    missing, unexpected = [], []
    for frame in sorted(reference.keys() | probes.keys()):
        old, new = reference.get(frame), probes.get(frame)
        before, after = (row["values"] if row else {} for row in (old, new))
        missing += [(frame, path) for path in before if path not in after]
        unexpected += [(frame, path) for path in after if path not in before]
        for path, expected in before.items():
            if path in done or path not in after:
                continue
            actual = after[path]
            if "truncated" in _flags(expected) | _flags(actual):
                done.add(path)
                findings.append(_finding("probe_incomparable", "error", "Probe a smaller property. A cut value cannot be verified.",
                                         path=_clean(path), frame=frame, t=new["t"]))
                continue
            found = _difference(expected, actual, tolerance)
            if found:
                done.add(path)
                where, expected, actual = found
                findings.append(_finding(
                    "probe_divergence", "error",
                    "Inspect code that writes this property at or before this frame. Add denser probes before it to narrow the cause.",
                    path=_clean(path), where=_clean(where) if where else None, frame=frame, t=new["t"],
                    expected=_show(expected), actual=_show(actual)))
    for kind, samples, guidance in (
            ("probe_missing", missing, "Use the same probes and duration as the reference, and check for an early exit."),
            ("probe_unexpected", unexpected, "Use the same probes and duration as the reference, or record a new trusted reference.")):
        if samples:
            paths = list(dict.fromkeys(path for _, path in samples))
            findings.append(_finding(kind, "error", guidance, frame=samples[0][0], path=_clean(samples[0][1]),
                                     count=len(samples), paths=[_clean(path) for path in paths[:10]], path_count=len(paths)))
    return findings


def _limit(findings):
    """Merge duplicates, cap each kind and put errors first."""
    unique, kept, omitted = {}, {}, {}
    for item in findings:
        unique.setdefault(json.dumps(item, sort_keys=True), item)
    for item in unique.values():
        group = kept.setdefault(item["kind"], [])
        if len(group) < MAX_PER_KIND:
            group.append(item)
        else:
            omitted.setdefault((item["kind"], item["severity"]), []).append(item)
    result = [item for group in kept.values() for item in group]
    result += [_finding("findings_omitted", severity, "Fix the listed findings first, then rerun to see the rest.",
                        omitted_kind=kind, count=len(items)) for (kind, severity), items in omitted.items()]
    return sorted(result, key=lambda item: item["severity"] != "error")


def diagnose(result: dict, reference: dict | None = None, tolerance: float = 1e-5) -> list[dict]:
    """Return findings for one run. An empty list means no fault was found in the evidence supplied.

    A reference must be a clean run of the same plan. Numbers match within the
    absolute tolerance. Booleans never match numbers. Any finding with severity
    "error" means the run failed or could not be verified.
    """
    if not _number(tolerance) or not 0 <= tolerance < math.inf:
        raise ValueError("tolerance must be a finite, non-negative number")
    findings, probes = _inspect(result)
    if reference is None:
        return _limit(findings)
    faults, trusted = _inspect(reference)
    faults = sorted({item["kind"] for item in faults if item["severity"] == "error"})
    if faults or not trusted or not any(row["values"] for row in trusted.values()):
        findings.append(_finding("bad_reference", "error", "Record a clean reference run with probes. Nothing was compared.",
                                 faults=faults or ["no_probes"]))
    elif probes is None:
        findings.append(_finding("comparison_skipped", "error", "Fix the run failure first, then compare it with the reference.",
                                 message="run has no usable probes"))
    else:
        clocks = [key for key in ("physics_fps", "fps") if _difference(reference.get(key), result.get(key), 0)]
        if clocks:
            findings.append(_finding("reference_mismatch", "error", "Record both runs with the same plan and project tick rate.",
                                     fields=clocks))
        else:
            findings += _compare(trusted, probes, tolerance)
    return _limit(findings)
