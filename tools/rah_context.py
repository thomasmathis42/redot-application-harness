"""Bounded source hints for Deep reports. Never execute project code."""

from __future__ import annotations

from pathlib import Path
import re
import stat

import rah_locate
from rah_diagnose import _clean


# Mask even ordinary literals. An unfinished string hides the rest of the file.
TOKEN = re.compile(r"""#[^\n]*|(?P<q>'''|"{3}|'|")(?:\\[\s\S]|(?!(?P=q))[^\\])*(?:(?P=q)|\\?\Z)""")
GUARD = re.compile(r"(?:if|elif|else|for|while|match)\b")
ASSIGN = re.compile(rf"(?:self\.)?({rah_locate.NAME})\s*[-+*/%]?=(?!=)")
CALL = re.compile(rf"\b({rah_locate.NAME})\s*\(")


def _lines(text):
    def mask(match):
        token = match[0]
        return "" if token.startswith("#") else '"..."' + "\n" * token.count("\n")

    return [""] + [line.rstrip() if len(line) <= rah_locate.MAX_LINE else ""
                   for line in TOKEN.sub(mask, text).split("\n")]


def _snippet(line):
    text = _clean(" ".join(line.split()))
    return text if len(text) <= 120 else text[:117] + "..."


def _context(lines, at):
    """Walk back through enclosing blocks, early returns and local definitions."""
    chosen = {at}
    needed = set(re.findall(rah_locate.NAME, lines[at]))
    block = level = len(lines[at]) - len(lines[at].lstrip())
    if not block:
        return [f"{at}: {_snippet(lines[at])}"]
    early = []
    branch = None
    calls = []
    for i in range(at - 1, max(0, at - 41), -1):
        code = lines[i].lstrip()
        if not code:
            continue
        indent = len(lines[i]) - len(code)
        if not indent or rah_locate.FUNC.match(code):
            break
        if indent > level and re.match(r"(return|break|continue)\b", code):
            early = [i]
        elif early and indent > level and GUARD.match(code):
            early.append(i)
        inline = re.search(r":\s*(return|break|continue)\b", code)
        sibling = branch == indent and re.match(r"(if|elif)\b", code)
        guard = (indent < level and code.endswith(":") or sibling
                 or (indent == level and GUARD.match(code) and (early or inline)))
        definition = rah_locate.VAR.match(code) or ASSIGN.match(code)
        if guard or (indent <= level and definition and definition[1] in needed):
            chosen.add(i)
            needed.update(re.findall(rah_locate.NAME, code))
            if guard:
                branch = indent if re.match(r"(elif|else)\b", code) else None
                if early and len(chosen) + len(early) <= 6:
                    chosen.update(early)
        elif indent == level and CALL.search(code) and not definition and not GUARD.match(code):
            calls.append(i)
        if indent <= level:
            level, early = indent, []
        if len(chosen) >= 6:
            break

    # Include nearby calls in the same block, e.g. updates after a state change.
    for i in range(at + 1, min(len(lines), at + 9)):
        code = lines[i].lstrip()
        if not code:
            continue
        if len(lines[i]) - len(code) != block or GUARD.match(code) or rah_locate.FUNC.match(code):
            break
        if CALL.search(code):
            calls.append(i)
    chosen.update(sorted(calls, key=lambda i: abs(i - at))[:min(3, 6 - len(chosen))])
    return [f"{i}: {_snippet(lines[i])}" for i in sorted(chosen)]


def _guard_hints(name, path, lines, start):
    hints = []
    for i in range(start + 1, min(len(lines), start + 13)):
        code = lines[i]
        if code and not code[0].isspace():
            break
        if GUARD.match(code.lstrip()) or code.lstrip().startswith("return "):
            hints.append(f"possible {name} definition {_clean(path)}:{i} {_snippet(code)}")
            if len(hints) == 2:
                break
    return hints


def source_context(project: Path, report: dict, *, expected_key=None) -> dict:
    """Map writer and input sites to numbered code and tentative call sites."""
    wanted = {}
    sites = [s for cause in report.get("diagnosis", {}).get("causes", []) for s in cause.get("sites", [])[:3]]
    sites.extend(group.get("input_handler") for group in report.get("groups", []))
    for site in sites:
        if not isinstance(site, dict):
            continue
        path, line = site.get("script"), site.get("line")
        if isinstance(path, str) and path.endswith(".gd") and type(line) is int and line > 0:
            wanted.setdefault(path, set()).add(line)
    if not wanted:
        return {}
    try:
        info = project.lstat()
        if stat.S_ISLNK(info.st_mode) or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
            return {}
        files, _, _ = rah_locate._load(project)
        if expected_key is not None and rah_locate.source_key(files) != expected_key:
            return {}
    except (OSError, ValueError):
        return {}

    # Report strings are only keys into the guarded project snapshot.
    result, functions = {}, {}
    for path, numbers in wanted.items():
        if path not in files:
            continue
        lines = _lines(files[path])
        function = None
        for i, line in enumerate(lines):
            if not line:
                continue
            if not line[0].isspace():
                opening = rah_locate.FUNC.match(line)
                function = opening[1] if opening else None
            if i in numbers:
                result[path, i] = _context(lines, i)
                if function:
                    functions[path, i] = function

    # A guard can hide the deciding comparison in another function. Follow
    # one step only and omit names with competing definitions.
    dependencies = {key: [name for row in rows if GUARD.match(row.partition(": ")[2])
                          for name in CALL.findall(row)] for key, rows in result.items()}
    wanted_names = {name for names in dependencies.values() for name in names}
    definitions = {}
    callers = {name: [] for name in functions.values()}
    if callers or wanted_names:
        for path, text in files.items():
            if not path.endswith(".gd") or len(path) > 120 or not path.isprintable():
                continue
            lines = _lines(text)
            for i, line in enumerate(lines):
                if "(" not in line:
                    continue
                if opening := rah_locate.FUNC.match(line):
                    name = opening[1]
                    if name in wanted_names:
                        definitions[name] = [] if name in definitions else _guard_hints(name, path, lines, i)
                    continue
                for name in set(CALL.findall(line)):
                    if name in callers and len(callers[name]) < 2:
                        callers[name].append(f"possible caller {_clean(path)}:{i} {_snippet(line)}")
        for key, name in functions.items():
            result[key].extend(callers[name])
        for key, names in dependencies.items():
            result[key].extend([hint for name in dict.fromkeys(names)
                                for hint in definitions.get(name, [])][:4])
    return result
