#!/usr/bin/env python3
"""Compare raw reference saves and canonical stock-reader dumps (stdlib only).

Public API: normalize_tscn, normalize_files, structural_diff,
load_expected_differences, compare_text, compare_logs, compare_structures, compare.
CLI: python tools/rah_diff.py compare <a> <b> [--case <id>]
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass, field
import difflib
import fnmatch
import json
from pathlib import Path
import re
import sys
from typing import Any, Iterable, Mapping


DEFAULT_EXPECTED = Path(__file__).resolve().parents[1] / "engine/expected_differences.cfg"
_QUOTED = r'"(?:\\.|[^"\\])*"'
_HEADER = re.compile(
    r'(?P<header>^\[(?P<kind>gd_scene|gd_resource|ext_resource|sub_resource)\b[^\n]*\])'
    r'|' + _QUOTED + r'|;[^\n]*', re.M
)
_ATTRIBUTE = re.compile(r'(\b\w+\s*=\s*)(' + _QUOTED + r'|[^\s\]]+)')
_TOKEN = re.compile(
    r'(?P<ref>\b(?P<kind>ExtResource|SubResource)\(\s*"(?P<id>[^"\\]+)"\s*\))'
    r'|(?P<string>' + _QUOTED + r')|(?P<comment>;[^\n]*)'
)


def _headers(text: str) -> Iterable[tuple[str, dict[str, str]]]:
    for match in _HEADER.finditer(text):
        if not match["header"]:
            continue
        attrs = {m[1].split("=")[0].strip(): m[2].strip('"')
                 for m in _ATTRIBUTE.finditer(match[0])}
        yield match["kind"], attrs


def normalize_tscn(text: str | bytes, original: str | bytes | None = None,
                   *, uid_map: dict[str, str] | None = None,
                   preserved_uids: Iterable[str] = ()) -> str:
    """Normalise generated IDs, retaining fixture IDs and resource counts.

    IDs are numbered in declaration order. External numeric prefixes and sub-resource
    type prefixes remain significant. References change only outside strings/comments.
    Supply the same original fixture on both sides; omit it to renumber all IDs.
    Share uid_map across a sorted file set, separately for each side.
    """
    if isinstance(text, bytes):
        text = text.decode("utf-8")
    if isinstance(original, bytes):
        original = original.decode("utf-8")
    text = text.replace("\r\n", "\n")
    originals = list(_headers(original or ""))
    keep_uids = set(preserved_uids) | {a["uid"] for _, a in originals if "uid" in a}
    keep = {kind: {a["id"] for k, a in originals if k == kind and "id" in a}
            for kind in ("ext_resource", "sub_resource")}
    ids: dict[str, dict[str, str]] = {kind: {} for kind in keep}
    uids = uid_map if uid_map is not None else {}

    for kind, attrs in _headers(text):
        uid = attrs.get("uid")
        if uid is not None and uid not in keep_uids and uid not in uids:
            uids[uid] = f"<new-uid-{len(uids) + 1}>"
        old = attrs.get("id")
        if kind == "ext_resource" and old is not None and "_" not in old:
            continue
        if kind in ids and old is not None and old not in keep[kind] and old not in ids[kind]:
            prefix = old.split("_", 1)[0]
            marker = "e" if kind == "ext_resource" else "s"
            number = len(ids[kind]) + 1
            candidate = f"{prefix}_<{marker}-{number}>"
            while candidate in keep[kind] or candidate in ids[kind].values():
                number += 1
                candidate = f"{prefix}_<{marker}-{number}>"
            ids[kind][old] = candidate

    def replace_header(match: re.Match) -> str:
        if not match["header"]:
            return match[0]
        kind = match["kind"]

        def replace_attribute(attr: re.Match) -> str:
            key = attr[1].split("=")[0].strip()
            value = attr[2].strip('"')
            if key == "uid" and value not in keep_uids:
                return attr[1] + '"' + uids[value] + '"'
            if key == "id" and kind in ids and value in ids[kind]:
                return attr[1] + '"' + ids[kind][value] + '"'
            return attr[0]

        return _ATTRIBUTE.sub(replace_attribute, match[0])

    text = _HEADER.sub(replace_header, text)

    def replace_reference(match: re.Match) -> str:
        if not match["ref"]:
            return match[0]
        kind = "ext_resource" if match["kind"] == "ExtResource" else "sub_resource"
        replacement = ids[kind].get(match["id"])
        if replacement is None:
            return match[0]
        return match[0].replace('"' + match["id"] + '"', '"' + replacement + '"')

    return _TOKEN.sub(replace_reference, text)


def normalize_files(files: Mapping[str, str | bytes],
                    originals: Mapping[str, str | bytes] | None = None) -> dict[str, str]:
    """Normalise one side of a file set in res:// path order, sharing UID numbering."""
    originals = originals or {}
    keep_uids = set()
    for text in originals.values():
        if isinstance(text, bytes):
            text = text.decode("utf-8")
        keep_uids.update(attrs["uid"] for _, attrs in _headers(text) if "uid" in attrs)
    uid_map: dict[str, str] = {}
    result = {}
    for path in sorted(files):
        _res_path(path)
        result[path] = normalize_tscn(files[path], originals.get(path), uid_map=uid_map,
                                      preserved_uids=keep_uids)
    return result


@dataclass(frozen=True)
class Difference:
    pointer: str
    kind: str  # added, removed, changed; distinguishes a missing key from JSON null
    before: Any = None
    after: Any = None


def structural_diff(before: Any, after: Any, pointer: str = "") -> list[Difference]:
    """Return deterministic RFC 6901 pointers. Arrays retain their semantic order."""
    if type(before) is not type(after):
        return [Difference(pointer, "changed", before, after)]
    changes = []
    if isinstance(before, dict):
        for key in sorted(before.keys() | after.keys()):
            path = pointer + "/" + str(key).replace("~", "~0").replace("/", "~1")
            if key not in before:
                changes.append(Difference(path, "added", after=after[key]))
            elif key not in after:
                changes.append(Difference(path, "removed", before=before[key]))
            else:
                changes.extend(structural_diff(before[key], after[key], path))
    elif isinstance(before, list):
        for index in range(max(len(before), len(after))):
            path = pointer + "/" + str(index)
            if index >= len(before):
                changes.append(Difference(path, "added", after=after[index]))
            elif index >= len(after):
                changes.append(Difference(path, "removed", before=before[index]))
            else:
                changes.extend(structural_diff(before[index], after[index], path))
    elif before != after:
        changes.append(Difference(pointer, "changed", before, after))
    return changes


@dataclass(frozen=True)
class ExpectedDifference:
    id: str
    case_glob: str
    file_glob: str
    pattern: re.Pattern
    channel: str = "file"

    def matches(self, case: str, file: str, line: str, *, channel: str = "file") -> bool:
        return (channel == self.channel and fnmatch.fnmatchcase(case, self.case_glob)
                and fnmatch.fnmatchcase(file, self.file_glob)
                and self.pattern.search(line) is not None)


def load_expected_differences(path: Path | str = DEFAULT_EXPECTED,
                              *, known_ids: Iterable[str] | None = None) -> list[ExpectedDifference]:
    """Parse strictly; optional known_ids lets the gate enforce its defect registry."""
    entries = []
    known = set(known_ids) if known_ids is not None else None
    for number, raw in enumerate(Path(path).read_text(encoding="utf-8").splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        fields = [part.strip() for part in line.split("|", 3)]
        if len(fields) != 4 or not all(fields):
            raise ValueError(f"invalid expected-difference entry at line {number}")
        id, case, file, regex = fields
        channel = "log" if file.startswith("log:") else "file"
        if channel == "log":
            file = file.removeprefix("log:")
            _res_path(file)
        if known is not None and id not in known:
            raise ValueError(f"unknown expected-difference id at line {number}")
        try:
            pattern = re.compile(regex)
        except re.error:
            raise ValueError(f"invalid expected-difference regex at line {number}") from None
        entries.append(ExpectedDifference(id, case, file, pattern, channel))
    return entries


@dataclass
class Comparison:
    unified_diff: str = ""
    unexpected_lines: list[str] = field(default_factory=list)
    differences: list[Difference] = field(default_factory=list)
    unexpected_structural: list[Difference] = field(default_factory=list)
    matched_ids: set[str] = field(default_factory=set)
    matched_entries: set[ExpectedDifference] = field(default_factory=set)
    unused_ids: set[str] = field(default_factory=set)

    @property
    def ok(self) -> bool:
        return not self.unexpected_lines and not self.unexpected_structural


def _res_path(path: str) -> None:
    if (not path.startswith("res://") or not path[6:] or "\\" in path
            or ":" in path[6:] or any(ord(c) < 32 for c in path)
            or any(p in (".", "..", "") for p in path[6:].split("/"))):
        raise ValueError("comparison labels must be project res:// paths")


def _check_safe_text(text: str) -> None:
    # Check decoded JSON as well as raw text, so escaped separators cannot hide paths.
    # Reject unsafe input instead of replacing it with an equal placeholder on both sides.
    if re.search(r"""(?i)(?<![\w])[a-z]:[\\/]|\\\\[^\s]|(?:^|[\s"'])/(?!/)\S""", text):
        raise ValueError("input contains a non-project filesystem path")


def _check_json(value: Any) -> None:
    if isinstance(value, str):
        _check_safe_text(value)
    elif isinstance(value, dict):
        for key, item in value.items():
            _check_safe_text(key)
            _check_json(item)
    elif isinstance(value, list):
        for item in value:
            _check_json(item)


def _matched(entries: Iterable[ExpectedDifference], case: str, file: str, line: str,
             *, channel: str = "file") -> set[str]:
    return {entry.id for entry in entries if entry.matches(case, file, line, channel=channel)}


def compare_text(before: str | bytes, after: str | bytes, *, case: str = "",
                 file: str = "res://scene.tscn", original: str | bytes | None = None,
                 expected: Iterable[ExpectedDifference] = (), normalized: bool = False) -> Comparison:
    """Compare exact UTF-8 bytes, including IDs, UIDs and line endings.

    original/normalized remain accepted for callers; neither enables normalization.
    normalize_files is available separately for mismatch diagnostics only.
    """
    return _compare_text(before, after, case=case, file=file, expected=expected, channel="file")


def compare_logs(before: list[str], after: list[str], *, case: str, file: str,
                 expected: Iterable[ExpectedDifference] = ()) -> Comparison:
    """Compare ordered diagnostic lines; only log-scoped rules can cover changes."""
    return _compare_text("".join(line + "\n" for line in before),
                         "".join(line + "\n" for line in after),
                         case=case, file=file, expected=expected, channel="log")


def _compare_text(before: str | bytes, after: str | bytes, *, case: str, file: str,
                  expected: Iterable[ExpectedDifference], channel: str) -> Comparison:
    _res_path(file)
    entries = list(expected)
    if isinstance(before, bytes):
        before = before.decode("utf-8")
    if isinstance(after, bytes):
        after = after.decode("utf-8")
    _check_safe_text(before)
    _check_safe_text(after)
    # Keep line terminators so a missing final newline remains a real byte difference.
    lines = list(difflib.unified_diff(before.splitlines(keepends=True), after.splitlines(keepends=True),
                                    fromfile=file, tofile=file))
    rendered = [line if line.endswith("\n") else line + "\n\\ No newline at end of file\n"
                for line in lines]
    result = Comparison(unified_diff="".join(rendered))
    for line in lines[2:]:
        if line.startswith(("+", "-")):
            ids = _matched(entries, case, file, line.rstrip("\n"), channel=channel)
            result.matched_ids.update(ids)
            result.matched_entries.update(entry for entry in entries if entry.matches(case, file, line.rstrip("\n"), channel=channel))
            if not ids:
                result.unexpected_lines.append(line)
    result.unused_ids = {entry.id for entry in entries} - result.matched_ids
    return result


def compare_structures(before: Any, after: Any, *, case: str = "",
                       file: str = "res://scene.tscn",
                       expected: Iterable[ExpectedDifference] = ()) -> Comparison:
    _res_path(file)
    _check_json(before)
    _check_json(after)
    entries = list(expected)
    result = Comparison(differences=structural_diff(before, after))
    for difference in result.differences:
        ids = _matched(entries, case, file, difference.pointer)
        result.matched_ids.update(ids)
        result.matched_entries.update(entry for entry in entries if entry.matches(case, file, difference.pointer))
        if not ids:
            result.unexpected_structural.append(difference)
    result.unused_ids = {entry.id for entry in entries} - result.matched_ids
    return result


def compare(before: str | bytes, after: str | bytes, *, before_dump: Any, after_dump: Any,
            case: str = "", file: str = "res://scene.tscn", original: str | bytes | None = None,
            expected: Iterable[ExpectedDifference] = (), normalized: bool = False) -> Comparison:
    """Both structural and raw byte checks must pass or match explicit rules."""
    entries = list(expected)
    result = compare_text(before, after, case=case, file=file, original=original,
                          expected=entries, normalized=normalized)
    structure = compare_structures(before_dump, after_dump, case=case, file=file, expected=entries)
    result.differences = structure.differences
    result.unexpected_structural = structure.unexpected_structural
    result.matched_ids.update(structure.matched_ids)
    result.matched_entries.update(structure.matched_entries)
    result.unused_ids = {entry.id for entry in entries} - result.matched_ids
    return result


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    command = commands.add_parser("compare")
    command.add_argument("a", type=Path)
    command.add_argument("b", type=Path)
    command.add_argument("--case", default="")
    command.add_argument("--file", default="res://scene.tscn", help="logical res:// path for labels and rules")
    command.add_argument("--original", type=Path, help="original fixture text; retain its IDs")
    command.add_argument("--expected", type=Path, default=DEFAULT_EXPECTED)
    command.add_argument("--dump-a", type=Path)
    command.add_argument("--dump-b", type=Path)
    args = parser.parse_args(argv)
    try:
        expected = load_expected_differences(args.expected)
        common = dict(case=args.case, file=args.file, expected=expected)
        if bool(args.dump_a) != bool(args.dump_b):
            raise ValueError("both dump inputs are required")
        if args.a.suffix == args.b.suffix == ".json" and not args.dump_a:
            result = compare_structures(json.loads(args.a.read_text(encoding="utf-8")),
                                        json.loads(args.b.read_text(encoding="utf-8")), **common)
        else:
            original = args.original.read_bytes() if args.original else None
            if args.dump_a:
                result = compare(args.a.read_bytes(), args.b.read_bytes(), original=original,
                                 before_dump=json.loads(args.dump_a.read_text(encoding="utf-8")),
                                 after_dump=json.loads(args.dump_b.read_text(encoding="utf-8")), **common)
            else:
                result = compare_text(args.a.read_bytes(), args.b.read_bytes(), original=original, **common)
        for difference in result.unexpected_structural:
            print(json.dumps({"pointer": difference.pointer, "kind": difference.kind,
                              "before": difference.before, "after": difference.after}, sort_keys=True))
        if result.unexpected_lines:
            print(result.unified_diff, end="")
        for id in sorted(result.matched_ids):
            _check_safe_text(id)
            print("expected difference matched: " + id)
        for id in sorted(result.unused_ids):
            _check_safe_text(id)
            print("expected difference unused: " + id)
        return 0 if result.ok else 1
    except (OSError, ValueError, UnicodeError):
        # Exceptions can embed an input filename or content; never echo them.
        print("comparison input, path or expected-difference configuration is invalid", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
