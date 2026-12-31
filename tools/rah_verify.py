"""Check a staged RAH ZIP. Only --config on trusted source runs project code."""

import argparse
from contextlib import nullcontext
import hashlib
import io
import json
import os
from pathlib import Path, PureWindowsPath
import re
import stat
import subprocess
import sys
import tempfile
import threading
import zipfile

BUNDLE = Path(__file__).resolve().parents[1]
NOTICES = ("AUTHORS.md", "COPYRIGHT.txt", "LICENSE.txt", "REDOT_AUTHORS.md")
# The pinned Windows players contain upstream compiler paths. Never exempt
# another binary just because its filename or metadata looks like a player.
PLAYERS = {
    "2a6ce21df4fc916e59ab16026bb9ffdf8300e7fa9e810906a84df362f8e8ac35",
    "c33bdebae9260a862039d04bf66b6e2397f6046104acbfe5c790011acd3160ea",
}
ABSOLUTE = re.compile(rb"(?i)(?<![a-z0-9_/\\+])(?:[a-z]:[\\/](?!/)|[/]home[/]|[/][a-z][/](?=[\w.-]{2})|users[\\/]|\\\\[a-z0-9_.-]+\\)[a-z0-9_.-]+")
DEVELOPMENT = {".git", ".godot", ".rah", ".env", "export_credentials.cfg", "tests", "tools", "outputs",
               "references", "ported", "__pycache__", ".pytest_cache"}
MAX_MEMBER = 256 << 20
MAX_TOTAL = 2 << 30


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def require(condition, code):
    if not condition:
        raise ValueError(code)


def private_tokens():
    values = [os.getenv(key) for key in ("USERNAME", "COMPUTERNAME", "USERPROFILE", "APPDATA", "LOCALAPPDATA", "TEMP")]
    return [v.casefold() for v in values if v and len(v) > 1]


def private_content(data, tokens):
    # Test both byte alignments for wide strings embedded in binary data.
    for block in range(0, len(data), 1 << 20):
        chunk = data[max(0, block - 1024):block + (1 << 20)]
        if ABSOLUTE.search(chunk):
            return "machine_path"
        for encoding in ("utf-8", "utf-16-le", "utf-16-be"):
            if encoding != "utf-8" and b"\0" not in chunk:
                continue
            for offset in range(1 if encoding == "utf-8" else 2):
                text = chunk[offset:].decode(encoding, "replace").casefold()
                if any(value in text for value in tokens):
                    return "local_identifier"
                if encoding != "utf-8" and ABSOLUTE.search(text.encode("utf-8", "replace")):
                    return "machine_path"
    return None


def safe_part(part):
    if not part or part.endswith((".", " ")):
        return False
    if hasattr(os.path, "isreserved"):
        return not os.path.isreserved(part)
    return not PureWindowsPath(part).is_reserved()


def inspect_archive(archive, kind, report, extract=None):
    """Check the complete member set before extracting any trusted project."""
    tokens = private_tokens()
    findings = report["findings"]
    members = {}
    total = 0

    def flag(code, name):
        if len(findings) < 50:
            findings.append({"code": code, "member": name[:160]})
        else:
            report["truncated"] = True

    def visit(z, depth=0, prefix=""):
        nonlocal total
        require(depth <= 2, "archive_depth")
        seen = set()
        for entry in z.infolist():
            name = entry.filename
            parts = name.rstrip("/").split("/")
            lower = name.rstrip("/").casefold()
            report["entries"] += 1
            total += entry.file_size
            require(report["entries"] <= 4096 and entry.file_size <= MAX_MEMBER and total <= MAX_TOTAL, "archive_limit")
            require(name == entry.orig_filename and not re.search(r'[\\:<>"|?*\x00-\x1f]', name)
                    and all(safe_part(p) for p in parts)
                    and not stat.S_ISLNK(entry.external_attr >> 16) and lower not in seen, "unsafe_member")
            seen.add(lower)
            label = prefix + name
            if private_content(name.encode(), tokens):
                label = prefix + "<redacted>"
                flag("private_name", label)
            if any(p.casefold() in DEVELOPMENT for p in parts) or lower.endswith((".pdb", ".log", ".bak", ".pyc", ".pem", ".key")):
                flag("development_file", label)
            if entry.is_dir():
                continue
            data = z.read(entry)
            sha = hashlib.sha256(data).hexdigest()
            if not depth:
                members[name] = sha
                if kind == "windows":
                    if lower.endswith(".exe") and not data.startswith(b"MZ"):
                        flag("invalid_player", label)
                    if lower.endswith(".pck") and not data.startswith(b"GDPC"):
                        flag("invalid_pack", label)
                    if not (lower.endswith((".exe", ".dll", ".pck", ".ico", ".md", ".txt")) or
                            parts[-1].upper() in {"LICENSE", "LICENCE", "NOTICE", "COPYRIGHT", "AUTHORS", "COPYING", "README"}):
                        flag("unexpected_file", label)
                elif lower.endswith((".pck", ".exe")):
                    flag("unexpected_build", label)
            if sha not in PLAYERS:
                reason = private_content(data, tokens)
                if reason:
                    flag(reason, label)
            if data.startswith(b"PK\x03\x04") or lower.endswith((".zip", ".docx", ".xlsx", ".pptx")):
                with zipfile.ZipFile(io.BytesIO(data)) as nested:
                    visit(nested, depth + 1, label + "!")

    visit(archive)
    for notice in NOTICES:
        name = "third_party/Redot/" + notice
        if name not in members:
            flag("missing_notice", name)
        elif members[name] != digest(BUNDLE / "licenses" / notice):
            flag("notice_mismatch", name)
    if kind == "source":
        for required in ("project.godot", "export_presets.cfg"):
            if required not in members:
                flag("missing_input", required)
    else:
        players = [n for n in members if n.lower().endswith(".exe") and not n.lower().endswith(".console.exe")]
        packs = [n for n in members if n.lower().endswith(".pck")]
        if len(players) != 1 or packs != [players[0][:-4] + ".pck"]:
            flag("player_pair", "<windows>")
        else:
            report["pack_sha256"] = members[packs[0]]
    if extract and not findings:
        for name, sha in members.items():
            target = extract / name
            target.parent.mkdir(parents=True, exist_ok=True)
            data = archive.read(name)
            require(hashlib.sha256(data).hexdigest() == sha, "changed_entry")
            with target.open("xb") as stream:
                stream.write(data)


def rebuild(project, config, summary):
    """Use the shipped launcher, with its own project copy, job and user profile."""
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("RAH_")}
    cmd = [BUNDLE / "rah.exe", "serve", "--project", project, "--data-root", project.parent / "data",
           "--redot", BUNDLE / "redot.windows.editor.x86_64.exe", "--session", "verify",
           "--template-config", config, "--template-python", sys.executable,
           "--deny", os.getenv("RAH_DENY", ""), "--startup-timeout", "180", "--call-timeout", "240"]
    with subprocess.Popen(cmd, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.DEVNULL, creationflags=subprocess.CREATE_NO_WINDOW) as proc:
        watchdog = threading.Timer(480, proc.kill)
        watchdog.start()
        seq = 0

        def send(method, params, notify=False):
            nonlocal seq
            seq += 1
            request = dict(jsonrpc="2.0", method=method, params=params)
            if not notify:
                request["id"] = seq
            proc.stdin.write(json.dumps(request).encode() + b"\n")
            proc.stdin.flush()
            if notify:
                return
            for raw in proc.stdout:
                reply = json.loads(raw)
                if reply.get("id") == seq:
                    require("result" in reply and not reply["result"].get("isError"), "tool_failed")
                    return reply["result"]
            raise ValueError("editor_stopped")

        def call(tool, **args):
            summary["stage"] = tool
            return send("tools/call", {"name": tool, "arguments": args})["structuredContent"]

        try:
            send("initialize", dict(protocolVersion="2025-06-18", capabilities={},
                                    clientInfo=dict(name="rah-verify", version="1")))
            send("notifications/initialized", {}, notify=True)
            require(call("host_info")["ready"], "not_ready")
            files = call("file_list", recursive=True, limit=5000)
            imports = [f for f in files["files"] if f["imported"]]
            summary["imports"] = len(imports)
            require(not files["truncated"] and all(f["import_valid"] for f in imports), "invalid_import")
            scripts = call("script_validate", dir="res://")
            summary.update(scripts=scripts["total"], invalid=scripts["invalid"],
                           warnings=sum(len(s["warnings"]) for s in scripts["scripts"]))
            require(not scripts["invalid"] and not scripts.get("truncated"), "invalid_scripts")
            export = call("project_export", preset="Windows Desktop", debug=False)
            require(not any(export.get(key) for key in ("errors", "warnings", "editor_errors", "editor_warnings",
                                                        "truncated", "editor_diagnostics_truncated")), "export_diagnostics")
            require(export["template"]["source"] == "official", "custom_template")
            pack, = [f for f in export["files"] if f["name"].endswith(".pck")]
            summary["pack_sha256"] = pack["sha256"]
            summary["stage"] = "shutdown"
        finally:
            # Let the launcher release the editor and workspace handles on
            # refusals too. Forced termination can race temporary file cleanup.
            try:
                proc.stdin.close()
                code = proc.wait(timeout=30)
            except (OSError, subprocess.TimeoutExpired):
                proc.kill()
                code = -1
            finally:
                watchdog.cancel()
        require(code == 0, "shutdown_failed")
        summary["stage"] = "passed"


def verify(path, kind, config=None, expected_pack_sha256=None):
    report = dict(status="failed", kind=kind, findings=[], entries=0,
                  limitations=["third_party_credits_require_review", "opaque_payloads_not_unpacked"])
    stage = "archive"
    try:
        report["sha256"] = digest(path)
        if expected_pack_sha256 is not None:
            require(kind == "source" and config and re.fullmatch("[a-f0-9]{64}", expected_pack_sha256),
                    "invalid_pack_pin")
        with (tempfile.TemporaryDirectory() if kind == "source" and config else nullcontext()) as tmp:
            project = Path(tmp) / "project" if tmp else None
            with zipfile.ZipFile(path) as archive:
                inspect_archive(archive, kind, report, project)
            if not report["findings"] and project:
                stage = "rebuild"
                report["rebuild"] = {"stage": "launch"}
                try:
                    rebuild(project, config, report["rebuild"])
                    if expected_pack_sha256 is not None:
                        require(report["rebuild"]["pack_sha256"] == expected_pack_sha256, "pack_mismatch")
                        report["matched_pack_sha256"] = expected_pack_sha256
                except ValueError as exc:
                    if not re.fullmatch("[a-z_]+", str(exc)):
                        raise
                    report["findings"].append({"code": str(exc)})
        require(digest(path) == report["sha256"], "changed_zip")
        if not report["findings"]:
            report["status"] = "passed" if kind == "windows" or config else "static_only"
    except Exception as exc:
        # Never return process stderr, project text or a machine path to the client.
        code = str(exc) if isinstance(exc, ValueError) and re.fullmatch("[a-z_]+", str(exc)) else stage + "_failed"
        report["findings"].append({"code": code})
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("zip", type=Path)
    parser.add_argument("kind", choices=("source", "windows"))
    parser.add_argument("--config", type=Path)
    parser.add_argument("--expected-pack-sha256")
    args = parser.parse_args()
    result = verify(args.zip, args.kind, args.config, args.expected_pack_sha256)
    print(json.dumps(result, ensure_ascii=True))
    sys.exit(1 if result["status"] == "failed" else 0)
