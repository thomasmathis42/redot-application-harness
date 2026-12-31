"""Stable stdio entry point for a trusted, local Windows RAH channel (Python 3.11+)."""

from __future__ import annotations

import argparse
from contextlib import contextmanager
import hashlib
import json
import os
import stat
from pathlib import Path
import queue
import re
import secrets
import subprocess
import sys
import threading
import time
import uuid

EDITOR = "redot.windows.editor.x86_64.exe"
LINE_LIMIT = 16 * 1024 * 1024
OUTPUT = threading.Lock()


class Rejected(Exception):
    """A release failed its integrity or startup checks."""


class HandoffUnavailable(Exception):
    """An otherwise ready editor cannot hold its frame for replacement."""


def require(condition, reason):
    if not condition:
        raise Rejected(reason)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def fingerprint(files):
    return hashlib.sha256(json.dumps(files, sort_keys=True).encode()).hexdigest()


def inventory(folder):
    # Hash every payload file, including the native launcher, DLLs and Python helpers.
    files = {}
    pending = [folder]
    while pending:
        for path in pending.pop().iterdir():
            info = path.lstat()
            require(not getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT and not path.is_symlink(),
                    "linked release entry")
            if path.is_dir():
                pending.append(path)
            else:
                require(info.st_nlink == 1 and path.is_file(), "invalid release file")
                files[path.relative_to(folder).as_posix()] = digest(path)
    return files


def release(root, key):
    require(isinstance(key, str) and re.fullmatch("[0-9a-f]{64}", key), "invalid release ID")
    folder = root / "versions" / key
    require(folder.resolve() == folder and folder.is_dir(), "missing or linked release")
    files = inventory(folder)
    require(fingerprint(files) == key, "release content changed")
    marker = json.loads((folder / "build.json").read_bytes())
    require(marker["editor"][EDITOR] == files[EDITOR] and marker["launcher"]["rah.exe"] == files["rah.exe"],
            "build marker mismatch")
    return folder, marker


def encode(message):
    return json.dumps(message, separators=(",", ":")).encode() + b"\n"


def emit(line):
    with OUTPUT:
        sys.stdout.buffer.write(line)
        sys.stdout.buffer.flush()


def notify(text):
    emit(encode({"jsonrpc": "2.0", "method": "notifications/message",
                 "params": {"level": "warning", "logger": "rah", "data": text}}))


def notify_diagnostics(notices, late_log):
    if notices:
        notify({"notices": notices})
    # Each captured entry holds up to 16 KiB of text before escaping.
    # Keep even ASCII-escaped Unicode batches well below the MCP line limit.
    for offset in range(0, len(late_log), 64):
        notify({"late_log": late_log[offset:offset + 64]})


def notify_startup(child):
    notify_diagnostics(child.startup_notices, child.startup_late_log)
    child.startup_late_log = []


def launcher_error(key, *, sent):
    reason = ("Launcher stopped during this call. The outcome is unknown. "
              "Reconnect and check the workspace before retrying." if sent else
              "Launcher stopped before this request was forwarded. Reconnect to the channel.")
    emit(encode({"jsonrpc": "2.0", "id": key, "error": {"code": -32603, "message": reason}}))


def lines(stream):
    while line := stream.readline(LINE_LIMIT + 2):
        require(len(line.rstrip(b"\r\n")) <= LINE_LIMIT and line.endswith(b"\n"), "invalid MCP line")
        yield line


def client_lines(current):
    # A client waiting for a reply may never send another line. Keep the
    # supervisor responsive to launcher EOF without buffering a request stream.
    incoming = queue.Queue(maxsize=1)

    def read():
        try:
            # A daemon blocked in sys.stdin.buffer can hold its lock during
            # interpreter shutdown. Give this reader its own buffer.
            with open(sys.stdin.fileno(), "rb", closefd=False) as stream:
                for line in lines(stream):
                    incoming.put(line)
        except (OSError, Rejected) as error:
            incoming.put(error)
        else:
            incoming.put(None)

    threading.Thread(target=read, daemon=True).start()
    while True:
        try:
            line = incoming.get(timeout=0.25)
        except queue.Empty:
            child = current()
            if child is not None and child.stopped:
                raise ConnectionError("launcher stopped")
            continue
        if line is None:
            return
        if isinstance(line, Exception):
            raise line
        yield line


def message(line):
    try:
        value = json.loads(line)
        return value if isinstance(value, dict) else {}
    except (ValueError, RecursionError):
        return {}  # Forward malformed client messages unchanged for native diagnostics.


class Backend:
    """Only private probes and initialization are intercepted. Never replay a client edit."""

    def __init__(self, folder, args):
        self.upgrade_token = secrets.token_hex(32)
        self.process = subprocess.Popen([folder / "rah.exe", "serve", "--redot", folder / EDITOR, *args],
                                        stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        env=dict(os.environ, RAH_UPGRADE_TOKEN=self.upgrade_token),
                                        creationflags=subprocess.CREATE_NO_WINDOW)
        self.lock = threading.Lock()
        self.pending = set()
        self.private = {}
        self.stopped = False
        self.live = False
        self.startup_late_log = []
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()

    def read(self):
        try:
            for line in lines(self.process.stdout):
                msg = message(line)
                with self.lock:
                    if "id" in msg and "method" not in msg:
                        key = msg["id"]
                        probe = self.private.pop(key, None) if isinstance(key, str) else None
                        if probe is not None:
                            # A private host_info drains notices and delayed editor logs.
                            # Handle even a reply that arrives after the probe timed out.
                            replies, method = probe
                            result = msg.get("result")
                            if method == "tools/call" and isinstance(result, dict):
                                meta = result.get("_meta")
                                rows = meta.get("rah/late_log") if isinstance(meta, dict) else None
                                late = rows if isinstance(rows, list) else []
                                if self.live:
                                    info = result.get("structuredContent")
                                    notify_diagnostics(info.get("notices") if isinstance(info, dict) else None, late)
                                else:
                                    # Only accepted editors may report startup diagnostics.
                                    self.startup_late_log = late
                            replies.put((key, line))
                            continue
                        if isinstance(key, (str, int, float)):
                            self.pending.discard(key)
                    if self.live:
                        emit(line)
        except (OSError, Rejected):
            # A broken pipe or partial final line ends the transport.
            pass
        finally:
            with self.lock:
                for key, (replies, _) in self.private.items():
                    replies.put((key, None))
                self.private.clear()
                self.stop()

    def stop(self):
        # Called under lock. A failed write can race the final launcher replies.
        live = self.live
        self.live = False
        self.stopped = True
        if live:
            while self.pending:
                try:
                    launcher_error(self.pending.pop(), sent=True)
                except OSError:
                    break  # The client also closed its pipe.

    def send(self, line):
        self.process.stdin.write(line)
        self.process.stdin.flush()

    def forward(self, line, msg):
        request = isinstance(msg.get("id"), (str, int, float))
        with self.lock:
            if self.stopped:
                if request:
                    launcher_error(msg["id"], sent=False)
                raise ConnectionError("launcher stopped")
            if request:
                self.pending.add(msg["id"])
        try:
            self.send(line)
        except OSError:
            # Drain replies already written before the launcher stopped.
            self.reader.join(timeout=5)
            with self.lock:
                self.stop()
            raise

    def requests(self, calls, deadline):
        # Keep private IDs isolated until the reader sees each reply, even after a timeout.
        # Late replies go only to this call's queue.
        replies = queue.Queue()
        probes = [(uuid.uuid4().hex, method, params) for method, params in calls]
        with self.lock:
            if self.stopped:
                raise ConnectionError("launcher stopped")
            require(not self.pending and not self.private, "requests still pending")
            for key, method, _ in probes:
                self.private[key] = (replies, method)
        for index, (key, method, params) in enumerate(probes):
            try:
                self.send(encode({"jsonrpc": "2.0", "id": key, "method": method, "params": params}))
            except BaseException:
                with self.lock:
                    for unsent_key, _, _ in probes[index + 1:]:
                        self.private.pop(unsent_key, None)
                raise
        results = {}
        while len(results) < len(probes):
            key, reply = replies.get(timeout=max(0, deadline - time.monotonic()))
            if reply is None:
                raise ConnectionError("launcher stopped")
            parsed = message(reply)
            result = parsed.get("result")
            require("error" not in parsed and isinstance(result, dict) and not result.get("isError"),
                    "private probe failed")
            results[key] = result
        return [results[key] for key, _, _ in probes]

    def request(self, method, params, deadline):
        return self.requests(((method, params),), deadline)[0]

    def info(self, deadline, *, hold=False):
        params = {"name": "host_info", "arguments": {}}
        if hold:
            params["_meta"] = {"rah/upgrade": self.upgrade_token}
        result = self.request("tools/call", params, deadline)
        info = result["structuredContent"]
        if hold and info.get("upgrade_ready") is True:
            meta = result.get("_meta")
            if not isinstance(meta, dict) or meta.get("rah/upgrade_held") is not True:
                raise HandoffUnavailable
        return info

    def idle(self):
        with self.lock:
            return not self.pending and not self.private

    def close(self):
        if self.process.stdout.closed:
            return
        self.live = False
        try:
            self.process.stdin.close()
        except OSError:
            pass
        try:
            self.process.wait(timeout=40)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait(timeout=10)
        if self.process.returncode:
            print(f"[rah] error: launcher exited with code {self.process.returncode}", file=sys.stderr, flush=True)
        self.reader.join(timeout=5)
        self.process.stdout.close()


def startup_notices(info):
    # An earlier editor may have consumed the marker before the client connected.
    # Recover only from the accepted editor's verdict, never a rejected reply.
    native = info.get("notices")
    notices = native.copy() if isinstance(native, list) else []
    reported = {(n["addon"], n["op"]) for n in notices
                if isinstance(n, dict) and n.get("kind") == "adapter_hung"
                and isinstance(n.get("addon"), str) and isinstance(n.get("op"), str)}
    for group in info["addons"]:
        adapters = group.get("adapters")
        ops = adapters.get("ops") if isinstance(adapters, dict) else None
        if not isinstance(ops, list):
            continue
        for op in ops:
            if not isinstance(op, dict) or op.get("state") != "hung" or op.get("route") != "button":
                continue
            diff = op.get("diff")
            if not isinstance(diff, dict) or diff.get("reason") != "interrupted_call":
                continue
            addon, name, tool = group.get("id"), op.get("op"), op.get("tool")
            if not all(isinstance(s, str) and s for s in (addon, name, tool)) or (addon, name) in reported:
                continue
            notices.append({"kind": "adapter_hung", "addon": addon, "op": name, "tool": tool,
                            "message": "This adapter button remains disabled after an interrupted call. "
                                       "Check transaction_list for partial changes, then run addons_adapter_verify."})
            reported.add((addon, name))
    return notices


def start(verified, args, params, previous=None):
    folder, marker = verified
    child = Backend(folder, args)
    try:
        deadline = time.monotonic() + 180
        hello = child.request("initialize", params, deadline)
        require(hello["serverInfo"]["name"] == "rah" and hello["capabilities"]["tools"]["listChanged"],
                "incompatible MCP server")
        child.send(encode({"jsonrpc": "2.0", "method": "notifications/initialized"}))
        info_result, listing = child.requests((
            ("tools/call", {"name": "host_info", "arguments": {}}),
            ("tools/list", {}),
        ), deadline)
        info = info_result["structuredContent"]
        require(isinstance(info, dict) and info["ready"] and info["build_id"] == marker["module"]
                and info["redot"]["tag"] == marker["tag"] and info["patch_series"] == marker["patch_series"],
                "running build differs from release")
        if previous:
            require(all(info[k] == previous[k] for k in ("session", "project_alias", "projects", "project", "mode", "denied")),
                    "session identity changed")
        tools = listing["tools"]
        names = {t["name"] for t in tools if t["inputSchema"]["type"] == "object"}
        # host_info counts all registered tools. Discovery hides disabled add-on groups.
        hidden = set()
        for group in info["addons"]:
            members = set(group["tools"])
            if group["enabled"]:
                require(members <= names, "invalid catalog")
            else:
                hidden.update(members)
        require(len(names) == len(tools) and names.isdisjoint(hidden)
                and len(names) + len(hidden) == info["tool_count"] and not listing.get("nextCursor")
                and {"host_info", "game_run", "project_switch", "project_package"} <= names, "invalid catalog")
        child.projects = info["projects"]
        child.startup_notices = info.get("notices") if previous else startup_notices(info)
        child.live = True
        return child, hello
    except BaseException:
        child.close()
        raise


FAILURES = (OSError, ValueError, TypeError, KeyError, queue.Empty, Rejected, subprocess.SubprocessError)


def can_upgrade(info, mode):
    # A switched project, generated alias, GPU switch or enabled group is client state
    # that a new launcher cannot reconstruct from its original command line.
    return (info.get("upgrade_ready") is True and info.get("project_alias") == "initial"
            and info.get("mode") == mode and not any(group["enabled"] for group in info["addons"]))


def upgrade_info(child, mode, request_id, *, hold=False):
    deadline = time.monotonic() + 30
    try:
        info = child.info(deadline, hold=hold)
    except OSError:
        launcher_error(request_id, sent=False)
        raise
    except (queue.Empty, Rejected):
        # Imports can delay host_info and sandbox recovery can reject it.
        return None
    # Never act on a late acknowledgement, even if the reader queued it in time.
    if can_upgrade(info, mode) and info["projects"] == child.projects and time.monotonic() < deadline:
        return info
    return None


def serves_discovery(msg):
    return ("id" in msg and (msg.get("method") == "tools/list" or
            (msg.get("method") == "tools/call" and isinstance(msg.get("params"), dict)
             and msg["params"].get("name") == "host_info")))


@contextmanager
def project_catalog(path):
    """Pin the explicit catalog while the launcher reads it. None means unavailable."""
    if path is None:
        yield b""
        return
    handle = None
    try:
        content = None
        try:
            if sys.platform == "win32":
                import _winapi
                # FILE_SHARE_READ only. Deny edits and replacement from the
                # comparison through candidate startup and any rollback.
                handle = _winapi.CreateFile(str(path), _winapi.GENERIC_READ, 1, 0,
                                            _winapi.OPEN_EXISTING, 0x00200000, 0)  # OPEN_REPARSE_POINT
            info = path.lstat()
            if stat.S_ISREG(info.st_mode) and not getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
                with path.open("rb") as stream:
                    data = stream.read(65537)  # Match the launcher's 64 KiB limit.
                    if len(data) <= 65536:
                        content = data
        except OSError:
            pass
        yield content
    finally:
        if handle is not None:
            _winapi.CloseHandle(handle)


def serve(root, args, mode, projects=None):
    channel = root / "channel.json"
    child = None
    rejected = None
    deferred = None
    initialized = False
    try:
        for line in client_lines(lambda: child):
            msg = message(line)
            if child is None:
                if msg.get("method") == "ping" and "id" in msg:
                    emit(encode({"jsonrpc": "2.0", "id": msg["id"], "result": {}}))
                    continue
                if msg.get("method") != "initialize" or not isinstance(msg.get("id"), (str, int)):
                    if "id" in msg:
                        emit(encode({"jsonrpc": "2.0", "id": msg["id"],
                                     "error": {"code": -32600, "message": "initialize first"}}))
                    continue
                params = msg.get("params")
                pointer = json.loads(channel.read_bytes())
                key = pointer["current"]
                with project_catalog(projects) as original:
                    require(original is not None, "cannot read the project catalog")
                    try:
                        child, hello = start(release(root, key), args, params)
                    except FAILURES:
                        if not pointer.get("previous"):
                            raise
                        rejected = key
                        key = pointer["previous"]
                        child, hello = start(release(root, key), args, params)
                emit(encode({"jsonrpc": "2.0", "id": msg["id"], "result": hello}))
                continue
            if msg.get("method") == "notifications/initialized" and "id" not in msg and not initialized:
                initialized = True
                if rejected:
                    notify("Release failed startup checks. Using the previous verified release.")
                notify_startup(child)
                continue
            if not initialized and msg.get("method") != "ping":
                if "id" in msg:
                    emit(encode({"jsonrpc": "2.0", "id": msg["id"],
                                 "error": {"code": -32600, "message": "send notifications/initialized first"}}))
                continue
            if initialized and serves_discovery(msg) and child.idle():
                try:
                    target = json.loads(channel.read_bytes())["current"]
                except FAILURES:
                    target = key
                    notify("Cannot read the update channel. Keeping the running build.")
                if deferred and target != deferred[0]:
                    deferred = None
                if target != key and target != rejected:
                    info = upgrade_info(child, mode, msg["id"])
                    with project_catalog(projects) as current:
                        reason = None
                        verified = None
                        if current is None:
                            reason = "The project catalog is unavailable. Check the file and close any writer."
                        elif current != original:
                            reason = "Restore the original project catalog or reconnect to use a new one."
                        elif info is not None:
                            try:
                                verified = release(root, target), release(root, key)
                            except FAILURES:
                                rejected = target
                                notify("Update integrity check failed. Keeping the running build.")
                            else:
                                # The editor keeps processing frames while both releases are hashed.
                                try:
                                    info = upgrade_info(child, mode, msg["id"], hold=True)
                                except HandoffUnavailable:
                                    rejected = target
                                    reason = "The running editor cannot hand off safely. Reconnect to use the update."
                        if reason is None and info is None:
                            reason = "Wait for imports, save edits, collect jobs and return to the original session state."
                        if reason:
                            if deferred != (target, reason):
                                notify("Upgrade deferred. " + reason)
                                deferred = (target, reason)
                        elif verified is not None:
                            candidate, fallback = verified
                            child.close()
                            try:
                                child, _ = start(candidate, args, params, info)
                                key = target
                                rejected = None
                            except FAILURES:
                                rejected = target
                                try:
                                    child, _ = start(fallback, args, params, info)
                                except FAILURES:
                                    launcher_error(msg["id"], sent=False)
                                    raise
                                notify("Upgrade failed startup checks. Restored the previous verified release.")
                            notify_startup(child)
                            emit(encode({"jsonrpc": "2.0", "method": "notifications/tools/list_changed"}))
            child.forward(line, msg)
    finally:
        if child:
            child.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--project", required=True)
    parser.add_argument("--session", required=True)
    parser.add_argument("--mode", choices=("data", "gpu"), default="data")
    for name in ("projects", "data-root", "delivery-root", "template-config", "template-python", "deny",
                 "startup-timeout", "call-timeout"):
        parser.add_argument("--" + name)
    parser.add_argument("--allow-mode-switch", action="store_true")
    options = parser.parse_args()
    args = []
    for name, value in vars(options).items():
        if value:
            args.append("--" + name.replace("_", "-"))
            if value is not True:
                args.append(value)
    serve(Path(__file__).resolve().parent, args, options.mode, Path(options.projects) if options.projects else None)


if __name__ == "__main__":
    try:
        main()
    except FAILURES:
        sys.exit("RAH channel failed. Check the project catalog, verified installations, session lock and startup logs.")
