"""List numeric proximity checks, such as abs(value - 40) <= 3, by reading GDScript as text.

Boundaries are hints for choosing inputs. Nothing here runs or evaluates project code,
and results hold only a field name, two numbers and an action from the given catalog.
"""

from __future__ import annotations

import math
from pathlib import Path
import re

from rah_locate import FUNC, MAX_LINE, NAME, REF, START, TOKENS, _blank, _load

MAX_BOUNDARIES = 32

NUMBER = r"[-+]?(?:\d[\d_]*(?:\.[\d_]*)?|\.\d[\d_]*)(?:[eE][-+]?\d+)?"
OPERAND = rf"({NUMBER}|(?:(?:{REF})\.)?{NAME}(?:\.{NAME})*)"
DISTANCE = rf"{START}abs[if]?\(\s*{OPERAND}\s*-\s*{OPERAND}\s*\)"
# Arithmetic around either side would change the radius, so those comparisons are skipped.
AFTER = re.compile(rf"{DISTANCE}\s*[<>]=?\s*{OPERAND}(?![\w.(\[]|\s*[-+*/%])")
BEFORE = re.compile(rf'(?<![\w.$%"/)\]]){OPERAND}\s*[<>]=?\s*{DISTANCE}(?!\.|\s*[-+*/%])')
THRESHOLD = re.compile(rf"\b(?:if|elif|while|and|or|return)\s+{OPERAND}\s*(?:[<>]=?|==)\s*{OPERAND}(?=\s*(?:$|:|and\b|or\b))")
CONST = re.compile(rf"const\s+({NAME})\s*(?::\s*\w+\s*)?:?=\s*({NUMBER})\s*;?")
PRESSED = re.compile(r'(\bnot\s+|!\s*)?(?<![\w.])(?:Input|event)\.is_action_(?:just_)?pressed\(\s*&?"([^"\n]+)"')
BRANCH = re.compile(r"(?:if|elif|while)\b")
CALL = re.compile(rf"{START}(?:self\.)?({NAME})\(")


def _statements(text):
    """Yield (function, indent, code) with continued lines joined and strings and comments hidden.

    Inner classes are skipped: their members are not the node's.
    """
    parts, depth, func, inner = [], 0, None, False
    for line in TOKENS.sub(lambda match: _blank(match).replace("\n", " "), text).split("\n"):
        if FUNC.match(line) and not line[0].isspace():
            parts, depth = [], 0  # Recover from source that this scanner could not balance.
        if not parts and not line.strip():
            continue
        line = line.rstrip()
        parts.append(line.removesuffix("\\"))
        depth = max(0, depth + sum(line.count(c) for c in "([{") - sum(line.count(c) for c in ")]}"))
        if depth or line.endswith("\\"):
            continue
        code, parts = " ".join(parts), []
        indent = len(code) - len(code.lstrip())
        code = code.strip() if len(code) <= MAX_LINE else ""
        if not indent:
            opening = FUNC.match(code)
            func, inner = opening and opening[1], bool(re.match(r"class\s", code))
        if not inner:
            yield func, indent, code


def _number(text):
    text = text.replace("_", "")
    value = float(text)
    return int(text) if text.lstrip("+-").isdigit() and math.isfinite(value) else value


def _comparisons(code, resolve):
    """Simple thresholds have zero radius. Require complete operands on both sides."""
    found = [(match.start(), match[1], match[2], match[3]) for match in AFTER.finditer(code)]
    found += [(match.start(), match[2], match[3], match[1]) for match in BEFORE.finditer(code)]
    found += [(match.start(), match[1], match[2], "0") for match in THRESHOLD.finditer(code)]
    for start, left, right, limit in sorted(found):
        if code[:start].rstrip().endswith(("+", "-", "*", "/", "%")):
            continue
        a, b, radius = resolve(left), resolve(right), resolve(limit)
        # Distance is symmetric, so the center can be on either side.
        if (a is None) == (b is None) or radius is None:
            continue
        field, center = (left, b) if a is None else (right, a)
        if math.isfinite(center) and 0 <= radius < math.inf:
            yield field.rpartition(".")[2], center, radius


def _scan(text, catalog):
    """Yield (field, center, radius, action) for one script, in source order."""
    statements = list(_statements(text))
    consts = {(func, match[1]): _number(match[2]) for func, _, code in statements
              if (match := CONST.fullmatch(code))}
    guards, ranges, calls, rows = [], [], {}, []
    for func, indent, code in statements:
        while guards and guards[-1][0] >= indent:
            guards.pop()
        while ranges and ranges[-1][0] >= indent:
            ranges.pop()
        own = [name for negated, name in PRESSED.findall(code) if not negated and name in catalog]
        if own and BRANCH.match(code):
            for _, nested in ranges:
                nested.extend(own)
        active = own or (guards[-1][1] if guards else [])
        if own and BRANCH.match(code):
            guards.append((indent, own))
        if active:
            for name in CALL.findall(code):
                calls.setdefault(name, {}).update(dict.fromkeys(active))
        if not any(op in code for op in ("<", ">", "==")):
            continue

        def resolve(operand):
            if re.fullmatch(NUMBER, operand):
                return _number(operand)
            return consts.get((func, operand), consts.get((None, operand)))

        # The distance check can enclose the input check instead.
        associated = active or []
        if not active and BRANCH.match(code):
            ranges.append((indent, associated))
        rows += [(row, func, associated) for row in _comparisons(code, resolve)]
    for row, func, active in rows:
        for action in dict.fromkeys(active or calls.get(func) or [None]):
            yield *row, action


def boundaries(project: Path, scripts: dict, actions: list[str]) -> list[dict]:
    """Return up to MAX_BOUNDARIES distinct {field, center, radius, action} hints.

    scripts is the node to script mapping of discovery. Only those scripts are searched,
    and only when they are inside the project. The action is the catalog input that guards
    the comparison, or else one that guards a call to its function in the same script. An
    action of None means that no such input was found. Several possible inputs give one
    hint each. This is advisory, so an unreadable or linked project gives no hints, not
    an error.
    """
    if not isinstance(scripts, dict):
        return []
    attached = dict.fromkeys(path for path in scripts.values() if isinstance(path, str)
                             and path.startswith("res://") and path.endswith(".gd"))
    if not attached:
        return []
    try:
        files, _, _ = _load(project)
    except (OSError, ValueError):
        return []
    catalog = {name for name in actions if isinstance(name, str)}
    found = {}
    for row in (row for path in attached for row in _scan(files.get(path, ""), catalog)):
        found[row] = None
        if len(found) == MAX_BOUNDARIES:
            break
    return [dict(zip(("field", "center", "radius", "action"), row)) for row in found]
