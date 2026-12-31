#!/usr/bin/env python3
"""Check that RAH's patches only change editor-only code (design, sections 10 and 13).

Rules:
- Files under editor/, modules/*/editor/, tests/ and modules/*/tests/ may change freely.
  (Test code is compiled only with tests=yes, never into release templates.)
- Files on the presentation exception list may only gain lines, and every added line must
  sit inside an added `#ifdef TOOLS_ENABLED` block that tests `rah_background`.
- Any other changed file fails the check.

The RAH module (modules/rah, copied in by rah_build.py) is allowed: it builds for editors
only.

The reference build's test-only code (engine/reference: the rah_reference module and the
RAHReferenceAccess friend lines) is never part of the shipped series: its presence in the
checkout fails the check.

Usage:
  python tools/check_boundary.py <redot checkout> <base commit>
Exit code 1 when the check fails.
"""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

FREE_PATTERNS = [
    re.compile(r"^editor/"),
    re.compile(r"^modules/[^/]+/editor/"),
    re.compile(r"^tests/"),
    re.compile(r"^modules/[^/]+/tests/"),
    # RAH's own module, copied in by rah_build.py. Its config.py builds it for editors only.
    re.compile(r"^modules/rah/"),
]

# Shared files where the presentation exception applies (design, section 10).
# platform/windows/display_server_windows.cpp: taskbar and Alt-Tab (owner decision, 2026-10-31).
EXCEPTION_FILES = {"main/main.cpp", "platform/windows/display_server_windows.cpp"}
EXCEPTION_FLAG = "rah_background"

# Test-only code of the differential reference build (design, section 14). It is applied by
# the `reference` stage only and must never reach the RAH build.
REFERENCE_MODULE = re.compile(r"^modules/rah_reference/")
REFERENCE_FRIEND = "RAHReferenceAccess"


def _git(src: Path, *args: str) -> str:
    return subprocess.run(["git", *args], cwd=src, check=True, capture_output=True, text=True,
                          encoding="utf-8", errors="replace").stdout


def changed_files(src: Path, base: str) -> list[str]:
    tracked = _git(src, "diff", "--name-only", base, "--").splitlines()
    untracked = _git(src, "ls-files", "--others", "--exclude-standard").splitlines()
    return sorted(set(tracked) | set(untracked))


def _check_exception_file(src: Path, base: str, path: str) -> list[str]:
    problems = []
    diff = _git(src, "diff", "-U0", base, "--", path)
    if not diff:
        return problems
    for line in diff.splitlines():
        if line.startswith("-") and not line.startswith("---"):
            problems.append(f"{path}: removes or changes an existing line: {line[1:].strip()[:80]}")
    # Walk the new file and record which lines are inside an allowed block.
    new_text = (src / path).read_text(encoding="utf-8", errors="replace").splitlines()
    added = set()
    for m in re.finditer(r"^@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@", diff, re.M):
        start = int(m.group(1))
        count = int(m.group(2)) if m.group(2) is not None else 1
        added.update(range(start, start + count))
    stack: list[dict] = []  # one entry per open #if: {"tools": bool, "added": bool, "flag": bool}
    allowed_lines = set()
    block_lines: list[list[int]] = []
    for idx, text in enumerate(new_text, start=1):
        s = text.strip()
        if re.match(r"#\s*if", s):
            stack.append({"tools": bool(re.match(r"#\s*ifdef\s+TOOLS_ENABLED\b", s)) and idx in added,
                          "flag": False, "start": idx})
            block_lines.append([])
        elif re.match(r"#\s*(else|elif)", s) and stack:
            if idx in added and stack[-1]["tools"]:
                problems.append(f"{path}:{idx}: added #else/#elif inside an exception block")
            stack[-1]["tools"] = False
        elif re.match(r"#\s*endif", s) and stack:
            top = stack.pop()
            lines = block_lines.pop()
            if top["tools"]:
                if not top["flag"]:
                    problems.append(f"{path}:{top['start']}: added TOOLS_ENABLED block doesn't test {EXCEPTION_FLAG}")
                allowed_lines.update(lines)
                allowed_lines.update({top["start"], idx})
            if block_lines:
                block_lines[-1].extend(lines)
        else:
            if block_lines:
                block_lines[-1].append(idx)
            if stack and any(e["tools"] for e in stack) and EXCEPTION_FLAG in s:
                for e in stack:
                    if e["tools"]:
                        e["flag"] = True
    for idx in sorted(added):
        if idx <= len(new_text) and idx not in allowed_lines and new_text[idx - 1].strip():
            problems.append(f"{path}:{idx}: added line outside an allowed TOOLS_ENABLED block")
    return problems


def _reference_line_problems(src: Path, base: str, path: str) -> list[str]:
    """Added lines that name the reference build's friend struct."""
    diff = _git(src, "diff", "-U0", base, "--", path)
    if not diff and (src / path).is_file():
        diff = "".join("+" + ln for ln in (src / path).read_text(encoding="utf-8", errors="replace").splitlines(True))
    return [f"{path}: adds reference-only code ({REFERENCE_FRIEND}); engine/reference is test-only"
            for line in diff.splitlines()
            if line.startswith("+") and not line.startswith("+++") and REFERENCE_FRIEND in line][:1]


def check(src: Path, base: str) -> list[str]:
    problems = []
    for path in changed_files(src, base):
        if REFERENCE_MODULE.match(path):
            problems.append(f"{path}: the reference build's module must not be in the RAH build")
            continue
        problems.extend(_reference_line_problems(src, base, path))
        if any(p.match(path) for p in FREE_PATTERNS):
            continue
        if path in EXCEPTION_FILES:
            problems.extend(_check_exception_file(src, base, path))
            continue
        problems.append(f"{path}: not editor-only and not on the exception list")
    return problems


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    problems = check(Path(sys.argv[1]), sys.argv[2])
    for p in problems:
        print(p)
    print("boundary check " + ("FAILED" if problems else "passed"))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
