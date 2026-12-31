#!/usr/bin/env python3
"""Official export templates for release-parity runs (design, section 11).

The templates come from the local configuration's [templates] section: `tpz` is the
official `.tpz` archive of the pinned release and `sha512` its published hash. They are
verified, then installed only into a sandbox's isolated user data, in
`<user data>/Redot/export_templates/<version>`, so the person's own editor settings and
templates are never touched. Nothing from the archive is ever committed.

Safety rules of the installer:
  - the destination must be the `appdata` folder of a launcher session: the launcher
    writes a `rah-sandbox` marker beside it, and any other folder (the person's own
    APPDATA included) is refused;
  - no component of the destination chain, from the volume root down, may be a link,
    junction or other reparse point;
  - the archive is hashed and read through one open handle, and hashed again afterwards,
    so a swapped archive cannot be verified or installed;
  - every installed file is compared by sha256 with the verified archive member, so an
    intact installation is reused without staging and a changed file of the same size is
    replaced;
  - when installation or repair is needed, the whole set is staged in a unique folder and
    published by one directory rename under an installer lock, so a reader sees a complete
    installation or the previous one.

Only the files Windows exports need are extracted, each under a fixed name, so archive
member names never become file system paths.

Usage:
  python tools/rah_templates.py install --user-data <APPDATA of a sandbox> [--config FILE]
"""

from __future__ import annotations

import argparse
import configparser
import contextlib
import hashlib
import os
import re
import shutil
import stat
import sys
import time
import uuid
import zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent

# The archive layout is `templates/<file>`; version.txt names the folder the editor reads.
FILES = (
    "windows_debug_x86_64.exe",
    "windows_debug_x86_64_console.exe",
    "windows_release_x86_64.exe",
    "windows_release_x86_64_console.exe",
)
PLACEHOLDER = re.compile(r"[<>]")
SHA512 = re.compile(r"[0-9a-f]{128}")
VERSION = re.compile(r"[A-Za-z0-9._-]{1,64}")
SESSION_ID = re.compile(r"[A-Za-z0-9_-]{1,128}")
MARKER_NAME = "rah-sandbox"
MARKER_MAGIC = "rah-sandbox-session 1"
LOCK_TIMEOUT_SECONDS = 300
REPARSE_POINT = 0x400


class TemplateError(RuntimeError):
    pass


def inputs(cfg) -> tuple[Path, str] | None:
    """The configured archive and hash, or None when either is absent or a placeholder."""
    return archive_inputs(cfg.get("templates", "tpz", ""), cfg.get("templates", "sha512", ""))


def archive_inputs(tpz: str, digest: str) -> tuple[Path, str] | None:
    tpz = tpz.strip()
    digest = digest.strip().lower()
    if not tpz or not digest or PLACEHOLDER.search(tpz) or not SHA512.fullmatch(digest):
        return None
    path = Path(tpz)
    return (path, digest) if path.is_file() else None


def _hash_stream(handle, algorithm: str) -> str:
    h = hashlib.new(algorithm)
    for block in iter(lambda: handle.read(1 << 20), b""):
        h.update(block)
    return h.hexdigest()


def sha512_of(path: Path) -> str:
    with open(path, "rb") as f:
        return _hash_stream(f, "sha512")


def sha256_of(path: Path) -> str:
    with open(path, "rb") as f:
        return _hash_stream(f, "sha256")


def archive_version(archive: zipfile.ZipFile) -> str:
    try:
        text = archive.read("templates/version.txt").decode("utf-8").strip()
    except (KeyError, UnicodeDecodeError):
        raise TemplateError("templates archive has no readable version.txt") from None
    if not VERSION.fullmatch(text):
        raise TemplateError("templates archive version is not a plain folder name")
    return text


# ---- Destination checks ---------------------------------------------------------------


def is_link(path: Path) -> bool:
    """True for a symbolic link, junction or any other reparse point."""
    try:
        info = os.lstat(path)
    except FileNotFoundError:
        return False
    return stat.S_ISLNK(info.st_mode) or bool(getattr(info, "st_file_attributes", 0) & REPARSE_POINT)


def check_chain(path: Path) -> Path:
    """The absolute form of path, refused when any existing component is a link."""
    absolute = Path(os.path.abspath(path))
    if ".." in Path(path).parts:
        raise TemplateError("destination path is not canonical")
    current = Path(absolute.anchor)
    for part in absolute.parts[1:]:
        current = current / part
        if is_link(current):
            raise TemplateError(f"destination path contains a link or junction at '{part}'")
    return absolute


def check_sandbox(user_data: Path) -> Path:
    """The sandbox APPDATA folder of a launcher session, or TemplateError."""
    root = check_chain(user_data)
    marker = root.parent / MARKER_NAME
    if root.name.lower() != "appdata" or not root.is_dir():
        raise TemplateError("destination is not the appdata folder of a sandbox session")
    try:
        if is_link(marker) or not marker.is_file():
            raise OSError
        lines = marker.read_text(encoding="utf-8").splitlines()
    except (OSError, UnicodeDecodeError):
        raise TemplateError("destination is not a sandbox session folder: the launcher's session marker is missing") from None
    if len(lines) < 2 or lines[0] != MARKER_MAGIC or not SESSION_ID.fullmatch(lines[1]) or root.parent.parent.name != lines[1]:
        raise TemplateError("destination is not a sandbox session folder: the session marker does not match it")
    return root


def _make_dir(path: Path) -> None:
    """Create one folder level, then make sure what exists there is a plain folder."""
    try:
        path.mkdir()
    except FileExistsError:
        pass
    if is_link(path) or not path.is_dir():
        raise TemplateError(f"destination '{path.name}' is not a plain folder")


@contextlib.contextmanager
def _installer_lock(path: Path):
    if is_link(path):
        raise TemplateError("installer lock path is a link")
    handle = open(path, "a+b")
    deadline = time.monotonic() + LOCK_TIMEOUT_SECONDS
    try:
        while True:
            try:
                if os.name == "nt":
                    import msvcrt

                    handle.seek(0)
                    msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
                else:
                    import fcntl

                    fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except OSError:
                if time.monotonic() > deadline:
                    raise TemplateError("another installer holds the template lock") from None
                time.sleep(0.05)
        yield
    finally:
        try:
            if os.name == "nt":
                import msvcrt

                handle.seek(0)
                msvcrt.locking(handle.fileno(), msvcrt.LK_UNLCK, 1)
            else:
                import fcntl

                fcntl.flock(handle, fcntl.LOCK_UN)
        except OSError:
            pass
        handle.close()


def _remove_tree(path: Path) -> None:
    """Remove a staging folder we own without ever following a link out of it."""
    if is_link(path):
        os.rmdir(path) if path.is_dir() else os.unlink(path)
        return
    shutil.rmtree(path, ignore_errors=True)


def _recover(base: Path) -> None:
    """Under the lock: drop interrupted stages and finish or undo an interrupted publish."""
    for entry in sorted(base.iterdir()):
        name = entry.name
        if name.startswith(".stage-"):
            _remove_tree(entry)
        elif name.startswith(".old-") and "-" in name[5:]:
            version = name[5 : name.rindex("-")]
            target = base / version
            if VERSION.fullmatch(version) and not os.path.lexists(target):
                os.rename(entry, target)  # The publish was interrupted after the old set moved aside.
            else:
                _remove_tree(entry)


def _verify_archive_digest(handle, expected: str, message: str) -> None:
    handle.seek(0)
    if _hash_stream(handle, "sha512") != expected:
        raise TemplateError(message)


def _installed_layout_matches(target: Path, names: dict[str, zipfile.ZipInfo], version: str) -> bool:
    """Quick check on folder structure, links, sizes and version.txt before hashing."""
    try:
        if is_link(target) or not target.is_dir():
            return False
        if sorted(p.name for p in target.iterdir()) != sorted(FILES + ("version.txt",)):
            return False
        marker = target / "version.txt"
        if is_link(marker) or not marker.is_file() or marker.read_text(encoding="utf-8") != version + "\n":
            return False
        for name in FILES:
            path = target / name
            if is_link(path) or not path.is_file() or os.lstat(path).st_size != names["templates/" + name].file_size:
                return False
        return True
    except (OSError, UnicodeDecodeError):
        return False


def _installed_matches_archive(
    target: Path,
    archive: zipfile.ZipFile,
    names: dict[str, zipfile.ZipInfo],
    version: str,
) -> bool:
    """Is the installed folder already the verified set (names, bytes and version.txt)?"""
    if not _installed_layout_matches(target, names, version):
        return False
    for name in FILES:
        path = target / name
        with archive.open(names["templates/" + name]) as source:
            expected = _hash_stream(source, "sha256")
        try:
            if is_link(path) or not path.is_file() or sha256_of(path) != expected:
                return False
        except OSError:
            return False
    return True


def _publish(base: Path, stage: Path, target: Path, version: str) -> None:
    """Replace target by stage with one rename; the previous set is moved aside first."""
    aside = None
    if os.path.lexists(target):
        if is_link(target):
            raise TemplateError("installed template folder is a link")
        aside = base / f".old-{version}-{uuid.uuid4().hex}"
        os.rename(target, aside)
    try:
        os.rename(stage, target)
    except OSError:
        if aside is not None:
            os.rename(aside, target)
        raise
    if aside is not None:
        _remove_tree(aside)


def install(tpz: Path, digest: str, user_data: Path) -> Path:
    """Verify the archive, then install it under a sandbox's user_data; returns the version folder."""
    root = check_sandbox(Path(user_data))
    expected_digest = digest.lower()
    # Unbuffered, so the second hash reads the file again rather than a cached copy.
    with open(tpz, "rb", buffering=0) as handle:
        _verify_archive_digest(handle, expected_digest, "templates archive differs from its configured sha512")
        handle.seek(0)
        with zipfile.ZipFile(handle) as archive:
            version = archive_version(archive)
            names = {i.filename: i for i in archive.infolist()}
            if any("templates/" + name not in names for name in FILES):
                raise TemplateError("templates archive lacks a required template file")
            redot = root / "Redot"
            _make_dir(redot)
            base = redot / "export_templates"
            _make_dir(base)
            check_chain(base)
            target = base / version
            with _installer_lock(redot / "rah-templates.lock"):
                _recover(base)
                if is_link(target):
                    raise TemplateError("installed template folder is a link")
                if _installed_matches_archive(target, archive, names, version):
                    # The archive must still be the verified one after it was read.
                    _verify_archive_digest(handle, expected_digest, "templates archive changed while it was installed")
                    return target
                stage = base / f".stage-{version}-{uuid.uuid4().hex}"
                stage.mkdir()
                try:
                    for name in FILES:
                        with archive.open(names["templates/" + name]) as source, open(stage / name, "xb") as out:
                            for block in iter(lambda: source.read(1 << 20), b""):
                                out.write(block)
                    (stage / "version.txt").write_text(version + "\n", encoding="utf-8", newline="\n")
                    # The archive must still be the verified one after it was read.
                    _verify_archive_digest(handle, expected_digest, "templates archive changed while it was installed")
                    _publish(base, stage, target, version)
                except BaseException:
                    _remove_tree(stage)
                    raise
    return target


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("command", choices=["install"])
    ap.add_argument("--config", default=str(REPO / "tools" / "build.local.ini"))
    ap.add_argument("--user-data", required=True, help="a sandbox session's appdata folder (launcher session)")
    a = ap.parse_args()
    config = configparser.ConfigParser(interpolation=None)
    try:
        config.read(a.config, encoding="utf-8")
    except (configparser.Error, UnicodeError):
        print("invalid template configuration", file=sys.stderr)
        return 1
    section = config["templates"] if config.has_section("templates") else {}
    supplied = archive_inputs(section.get("tpz", ""), section.get("sha512", ""))
    if supplied is None:
        print("not run: inputs missing ([templates] tpz and sha512)", file=sys.stderr)
        return 1
    try:
        folder = install(*supplied, Path(a.user_data))
    except TemplateError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    print(f"installed export templates into export_templates/{folder.name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
