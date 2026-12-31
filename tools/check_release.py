#!/usr/bin/env python3
"""Check the Git index, or each ZIP passed on the command line, for local paths.

Exit 0 for clean input, 1 for a path, 2 for an incomplete check. Locations use
one-based ordinals in Git or ZIP order so even unsafe names stay out of logs.
"""

from __future__ import annotations

import io
import os
import re
import subprocess
import sys
import zipfile
from pathlib import Path


# Require an actual component after a root. A bare drive prefix or a regular
# expression describing a path is common in the harness itself.
ROOT = re.compile(
    r"(?<!\w)[a-z]:(?:\\+|/(?!/))"
    r"|(?P<profile>(?<![\w/\\])(?:users[\\/]+|[/\\](?:home|users)[/\\]+)|file:[/]{3}(?:home|users)/)"
    r"|(?<![^\0\s\"'=:(])(?P<mount>/(?:mnt/)?[a-z]/)"
    # The harness documents UNC syntax using the literal server/share pair.
    r"|(?<![:\w/\\])(?:\\\\|//)(?!server[\\/]share\b)[\w-][\w.-]*[\\/](?![\\/])",
    re.IGNORECASE | re.ASCII,
)
COMPONENT = re.compile(r"[\w.~$@]")
BINARY_TAIL = re.compile(r"[\w.~$@][\w. @()+$~-]{0,254}(?:[\\/]+[\w.~$@]|\.\w{1,12}\b)")

# Locate possible roots before decoding binary data. A zero between ASCII
# characters works for both UTF-16 byte orders at either alignment.
ANCHOR = re.compile(
    rb"[:/\\]\0?[/\\]|[/\\]\0?(?:[hmu]|[a-z]\0?/)|u\0?s\0?e\0?r\0?s\0?[/\\]",
    re.IGNORECASE,
)


def has_path(text: str, binary: bool = False) -> bool:
    for match in ROOT.finditer(text):
        if match["profile"] or (not binary and not match["mount"]):
            if COMPONENT.match(text, match.end()):
                return True
            continue
        # Short runs of alternating slashes and letters occur in binary tables.
        tail = BINARY_TAIL.match(text, match.end())
        if tail and (not match["mount"] or len(tail[0]) > 3):
            return True
    return False


def check_bytes(data: bytes, where: str) -> None:
    if b"\0" not in data:
        text = data.decode("utf-8", "replace")
        if has_path(text, binary="\ufffd" in text):
            raise Leak(where)
        return
    for match in ANCHOR.finditer(data):
        pos = match.start()
        start = max(0, pos - 24)
        if data[pos + 1] == 0:
            # The first byte of the match is always the ASCII byte.
            for codec, offset in (("utf-16-le", pos), ("utf-16-be", pos - 1)):
                block = data[start + (offset - start) % 2:pos + 1024]
                if has_path(block.decode(codec, "replace"), True):
                    raise Leak(where)
        elif has_path(data[start:pos + 512].decode("utf-8", "replace"), True):
            raise Leak(where)


class Leak(Exception):
    """Only internally generated labels may be reported."""


def check_zip(data: bytes, where: str, depth: int = 0) -> None:
    if depth > 8:
        raise ValueError("excessive archive nesting")
    with zipfile.ZipFile(io.BytesIO(data)) as archive:
        check_bytes(archive.comment, where + " comment")
        for number, info in enumerate(archive.infolist(), 1):
            member = f"{where} member {number}"
            check_bytes(info.comment, member + " comment")
            check_bytes(info.extra, member + " extra")
            check_entry(info.orig_filename, archive.read(info), member, depth + 1)


def check_entry(name: str, data: bytes, where: str, depth: int = 0) -> None:
    if has_path(name):
        raise Leak(where + " name")
    if name.lower().endswith(".zip") or data.startswith(b"PK\x03\x04") or zipfile.is_zipfile(io.BytesIO(data)):
        check_zip(data, where, depth)
    else:
        check_bytes(data, where + " contents")


def check_index() -> None:
    git = ["git", "--no-replace-objects"]
    env = dict(os.environ, GIT_NO_LAZY_FETCH="1")
    listing = subprocess.check_output(
        git + ["ls-files", "-s", "-z", "--full-name", "--", ":/"],
        stderr=subprocess.DEVNULL, env=env,
    )
    if not listing or not listing.endswith(b"\0"):
        raise ValueError("empty or incomplete index")
    with subprocess.Popen(
        git + ["cat-file", "--batch"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL, env=env,
    ) as batch:
        for number, entry in enumerate(listing[:-1].split(b"\0"), 1):
            header, name = entry.split(b"\t", 1)
            mode, oid, stage = header.split()
            if stage != b"0" or mode == b"160000":
                raise ValueError("unmerged entry or submodule")
            batch.stdin.write(oid + b"\n")
            batch.stdin.flush()
            actual, kind, size = batch.stdout.readline().split()
            if actual != oid or kind != b"blob":
                raise ValueError("missing or unexpected object")
            data = batch.stdout.read(int(size))
            if len(data) != int(size) or batch.stdout.read(1) != b"\n":
                raise ValueError("truncated object")
            check_entry(os.fsdecode(name), data, f"index entry {number}")
        batch.stdin.close()
        if batch.wait():
            raise RuntimeError("git batch failed")


def main(args: list[str]) -> int:
    if args in (["-h"], ["--help"]):
        print(__doc__)
        return 0
    target = "Git index"
    try:
        if args:
            for number, arg in enumerate(args, 1):
                target = f"ZIP {number}"
                check_zip(Path(arg).read_bytes(), target)
        else:
            check_index()
    except Leak as leak:
        print(f"Local path detected in {leak}", file=sys.stderr)
        return 1
    except Exception as error:
        # Git, filesystem and ZIP exceptions can all contain private paths.
        print(f"Could not check {target} ({type(error).__name__})", file=sys.stderr)
        return 2
    print("Release path check passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
