"""Shared gate runner infrastructure: process containment, MCP client, logging and path helpers."""

from __future__ import annotations

from ctypes import wintypes
from pathlib import Path
import ctypes
import json
import ntpath
import os
import queue
import re
import shutil
import subprocess
import sys
import threading
import time

_TOOLS = str(Path(__file__).resolve().parent.parent)
if _TOOLS not in sys.path:
    sys.path.insert(0, _TOOLS)

import rah_build  # noqa: E402
import rah_crashes  # noqa: E402

REPO = Path(__file__).resolve().parent.parent.parent

FIXTURE = REPO / "tests" / "fixtures" / "minimal"

KNOWN_WARNINGS = REPO / "engine" / "known_warnings.cfg"

EDITOR_EXE = "redot.windows.editor.x86_64.exe"

CONSOLE_EXE = "redot.windows.editor.x86_64.console.exe"

results: list[tuple[str, bool, str]] = []

GATE_MUTEX = r"Local\RedotAgenticHarnessGates"


def record(gate: str, ok: bool, detail: str) -> None:
    gate = addons_stock_diagnostic(gate)
    detail = re.sub(r"[a-z]:[\\/][^\s\x00\"<>|]*", "<absolute path>", detail, flags=re.IGNORECASE)
    for name, label in (("USERNAME", "user name"), ("USERPROFILE", "user profile")):
        value = os.environ.get(name)
        if value:
            detail = re.sub(re.escape(value), lambda m: f"<{label}>", detail, flags=re.IGNORECASE)
    results.append((gate, ok, detail))
    print(f"[{'PASS' if ok else 'FAIL'}] {gate}: {detail}", flush=True)


def isolated_env(root: Path) -> dict:
    env = dict(os.environ)
    for name, sub in (("APPDATA", "appdata"), ("LOCALAPPDATA", "localappdata"), ("TEMP", "temp"), ("TMP", "temp")):
        d = root / sub
        d.mkdir(parents=True, exist_ok=True)
        env[name] = str(d)
    for k in ("RAH_PORT", "RAH_TOKEN", "RAH_SESSION"):
        env.pop(k, None)
    return env


class ProcessJob:
    """Assign a suspended child before it can launch descendants; fail closed."""
    def __init__(self):
        self.api = ctypes.WinDLL("kernel32", use_last_error=True)
        class Basic(ctypes.Structure):
            _fields_ = [("process_time", ctypes.c_int64), ("job_time", ctypes.c_int64),
                        ("flags", wintypes.DWORD), ("min_ws", ctypes.c_size_t),
                        ("max_ws", ctypes.c_size_t), ("active_limit", wintypes.DWORD),
                        ("affinity", ctypes.c_size_t), ("priority", wintypes.DWORD),
                        ("scheduling", wintypes.DWORD)]
        class IO(ctypes.Structure):
            _fields_ = [(n, ctypes.c_uint64) for n in
                        ("read_ops", "write_ops", "other_ops", "read_bytes", "write_bytes", "other_bytes")]
        class Extended(ctypes.Structure):
            _fields_ = [("basic", Basic), ("io", IO), ("process_memory", ctypes.c_size_t),
                        ("job_memory", ctypes.c_size_t), ("peak_process", ctypes.c_size_t),
                        ("peak_job", ctypes.c_size_t)]
        for name, args, result in (
            ("CreateJobObjectW", [ctypes.c_void_p, wintypes.LPCWSTR], wintypes.HANDLE),
            ("SetInformationJobObject", [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD], wintypes.BOOL),
            ("AssignProcessToJobObject", [wintypes.HANDLE, wintypes.HANDLE], wintypes.BOOL),
            ("TerminateJobObject", [wintypes.HANDLE, wintypes.UINT], wintypes.BOOL),
            ("QueryInformationJobObject", [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p,
                                           wintypes.DWORD, ctypes.c_void_p], wintypes.BOOL),
            ("CloseHandle", [wintypes.HANDLE], wintypes.BOOL),
        ):
            fn = getattr(self.api, name)
            fn.argtypes, fn.restype = args, result
        self.handle = self.api.CreateJobObjectW(None, None)
        if not self.handle:
            raise RuntimeError("process job creation failed")
        info = Extended()
        info.basic.flags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        if not self.api.SetInformationJobObject(self.handle, 9, ctypes.byref(info), ctypes.sizeof(info)):
            self.api.CloseHandle(self.handle)
            self.handle = None
            raise RuntimeError("process job containment setup failed")

    def start(self, cmd: list[str], **kwargs):
        proc = None
        try:
            if "env" in kwargs:
                kwargs["env"] = rah_crashes.symbol_env(cmd[0], kwargs["env"])
            proc = subprocess.Popen(cmd, creationflags=0x4, **kwargs)  # CREATE_SUSPENDED
            if not self.api.AssignProcessToJobObject(self.handle, wintypes.HANDLE(proc._handle)):
                raise RuntimeError("process job assignment failed")
            resume = ctypes.WinDLL("ntdll").NtResumeProcess
            resume.argtypes, resume.restype = [wintypes.HANDLE], ctypes.c_long
            if resume(wintypes.HANDLE(proc._handle)) != 0:
                raise RuntimeError("contained process resume failed")
            return proc
        except BaseException:
            if proc is not None:
                proc.kill()
                proc.wait()
            self.close()
            raise

    def close(self) -> None:
        if self.handle:
            try:
                if not self.api.TerminateJobObject(self.handle, 1):
                    raise RuntimeError("process job termination failed")
                # Basic accounting ends in total, active and terminated process counts.
                accounting = ctypes.create_string_buffer(48)
                deadline = time.monotonic() + 10
                while True:
                    if not self.api.QueryInformationJobObject(self.handle, 1, accounting, 48, None):
                        raise RuntimeError("process job cleanup verification failed")
                    active = wintypes.DWORD.from_buffer(accounting, 40).value
                    if not active:
                        break
                    if time.monotonic() >= deadline:
                        raise RuntimeError("process job cleanup timed out")
                    time.sleep(0.01)
            finally:
                self.api.CloseHandle(self.handle)
                self.handle = None


def run_bounded(cmd: list[str], cwd: Path, env: dict, timeout: int, *, merge_output: bool = False) -> tuple[int, str]:
    job = ProcessJob()
    p = None
    try:
        p = job.start(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT if merge_output else subprocess.PIPE,
                      text=True, encoding="utf-8", errors="replace")
        try:
            out, err = p.communicate(timeout=timeout)
            return p.returncode, out + (err or "")
        except subprocess.TimeoutExpired:
            job.close()
            p.kill()
            out, err = p.communicate()
            p.wait()
            return -999, out + (err or "")
    finally:
        try:
            job.close()
        finally:
            if p is not None:
                if p.poll() is None:
                    p.kill()
                p.wait()


def load_known_warnings(*, stock: bool = False) -> list[re.Pattern]:
    pats = []
    if KNOWN_WARNINGS.exists():
        for line in KNOWN_WARNINGS.read_text(encoding="utf-8").splitlines():
            line = line.strip()
            if line and not line.startswith(";") and not line.startswith("#"):
                # STOCK- defects apply only to output explicitly identified as stock.
                defect, expression = line.split("|", 1)
                if defect.strip().startswith("STOCK-") and not stock:
                    continue
                pats.append(re.compile(expression.strip()))
    return pats


def problem_lines(output: str, *, stock: bool = False) -> list[str]:
    known = load_known_warnings(stock=stock)
    bad = []
    for line in output.splitlines():
        if re.search(r"\b(ERROR|WARNING|SCRIPT ERROR|SHADER ERROR)\b", line) or "Leaked instance" in line or "ObjectDB instances leaked" in line:
            if not any(p.search(line) for p in known):
                bad.append(line.strip())
    return bad


def fresh_fixture(tmp: Path, name: str, fixture: str = "minimal") -> Path:
    dest = tmp / name
    if dest.exists():
        shutil.rmtree(dest)
    shutil.copytree(FIXTURE.parent / fixture, dest)
    return dest


class MCPClient:
    def __init__(self, cmd: list[str], env: dict):
        self.job = ProcessJob()
        self.proc = self.job.start(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        self.lines: queue.Queue = queue.Queue()
        self.stderr: list[str] = []
        self.readers = [threading.Thread(target=self._read, daemon=True),
                        threading.Thread(target=self._read_err, daemon=True)]
        try:
            for reader in self.readers:
                reader.start()
        except BaseException:
            self.close(timeout=0)
            raise
        self.next_id = 1

    def _read(self) -> None:
        for raw in self.proc.stdout:
            self.lines.put(raw.decode("utf-8", "replace").rstrip("\r\n"))
        self.lines.put(None)

    def _read_err(self) -> None:
        for raw in self.proc.stderr:
            self.stderr.append(raw.decode("utf-8", "replace").rstrip())

    def send_raw(self, text: str) -> None:
        self.proc.stdin.write((text + "\n").encode("utf-8"))
        self.proc.stdin.flush()

    def send(self, method: str, params: dict | None = None, notify: bool = False):
        msg = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            msg["params"] = params
        if notify:
            self.send_raw(json.dumps(msg))
            return None
        msg["id"] = self.next_id
        self.next_id += 1
        self.send_raw(json.dumps(msg))
        return msg["id"]

    def wait_for(self, pred, timeout: float) -> dict | None:
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                line = self.lines.get(timeout=max(0.001, deadline - time.time()))
            except queue.Empty:
                break
            if line is None:
                return None
            try:
                msg = json.loads(line)
            except json.JSONDecodeError:
                raise RuntimeError("non-JSON line on stdout")
            if pred(msg):
                return msg
        return None

    def request(self, method: str, params: dict | None = None, timeout: float = 120) -> dict:
        rid = self.send(method, params)
        msg = self.wait_for(lambda m: m.get("id") == rid, timeout)
        if msg is None:
            raise RuntimeError(f"no response to {method}")
        return msg

    def close(self, timeout: float = 90) -> int:
        try:
            try:
                self.proc.stdin.close()
            except (OSError, ValueError):
                pass
            try:
                return self.proc.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                return -999
        finally:
            try:
                self.job.close()
            finally:
                if self.proc.poll() is None:
                    self.proc.kill()
                self.proc.wait()
                for reader in self.readers:
                    if reader.ident is not None:
                        reader.join(timeout=10)
                self.proc.stdout.close()
                self.proc.stderr.close()


def start_client(cfg: rah_build.Config, project: Path, data_root: Path, session: str,
                 env_overlay: dict[str, str] | None = None, *, test_tools: bool = False,
                 deny: str | None = None, mode: str = "data", allow_mode_switch: bool = False,
                 projects: Path | None = None, template_config: Path | None = None,
                 delivery_root: Path | None = None) -> MCPClient:
    if getattr(cfg, "headless", False):
        if mode != "data":
            raise RuntimeError("--headless requires a data-mode client")
        # Project switching must not grant a later request permission to start a GPU editor.
        allow_mode_switch = False
    cmd = [str(cfg.work / "rah" / "rah.exe"), "serve", "--project", str(project), "--redot",
           str(cfg.work / "rah" / EDITOR_EXE), "--data-root", str(data_root), "--session", session]
    if delivery_root is not None:
        cmd.extend(["--delivery-root", str(delivery_root)])
    if template_config is not None:
        cmd.extend(["--template-config", str(template_config), "--template-python", sys.executable])
    if projects is not None:
        cmd.extend(["--projects", str(projects)])
    if mode != "data":
        cmd.extend(["--mode", mode])
    if allow_mode_switch:
        cmd.append("--allow-mode-switch")
    if test_tools:
        cmd.append("--test-tools")
    if deny is not None:
        cmd.extend(["--deny", deny])
    env = dict(os.environ)
    env.update(env_overlay or {})
    return MCPClient(cmd, env)


def initialize(c: MCPClient) -> dict:
    r = c.request("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                 "clientInfo": {"name": "rah-gates", "version": "1"}}, timeout=900)
    c.send("notifications/initialized", notify=True)
    return r


def stock_crash(output, quit_end, label, notes, *, identity=((), ())):
    crash = rah_crashes.classify(output, quit_end, addon_paths=identity[0], addon_libraries=identity[1])
    if crash.post_quit:
        if crash.kind == "E21":
            print(f"[NOTE] stock/E21: {label}: {crash.signature}; {crash_detail(crash)}", flush=True)
        elif crash.kind == "unknown":
            notes.append("unknown")
            print(f"[NOTE] stock/unknown: {label}: fresh-copy retry eligible (at most 2 retries); {crash_detail(crash)}", flush=True)
    return crash


def crash_detail(crash):
    return crash.kind + ": " + ("; ".join(addons_stock_diagnostic(re.sub(r" \((?!res://)[^()]*:\d+\)$", " (<source>)", frame))
                                          for frame in crash.frames)
                                or "no symbolized backtrace")


def addons_stock_diagnostic(line: str) -> str:
    # Discard the remainder of a line containing an absolute path (paths can have
    # spaces), then scrub standalone local identifiers as well.
    line = re.sub(r"(?i)(?<![a-z])[a-z]:[\\/].*|(?<!:)/(?:home/|Users/|tmp/|[a-z]/).*|\\\\.*",
                  "<local path>", line)
    needles = [str(REPO), str(Path.home()), *REPO.parts[1:]]
    needles.extend(os.environ.get(key, "") for key in
                   ("USERNAME", "USER", "COMPUTERNAME", "HOSTNAME", "USERPROFILE", "APPDATA", "LOCALAPPDATA", "TEMP", "TMP"))
    for needle in sorted(set(needles), key=len, reverse=True):
        if needle:
            line = re.sub(re.escape(needle), "<local>", line, flags=re.IGNORECASE)
    return line


def canonical(path: str | Path) -> str:
    return ntpath.normcase(ntpath.normpath(str(path).replace("/", "\\")))


def inside(path: str | Path, root: str | Path) -> bool:
    p, r = canonical(path), canonical(root)
    return ntpath.isabs(p) and p.startswith(r.rstrip("\\") + "\\")


def gate_lock(cfg, timeout: float = 4 * 3600):
    """Serialize gate runs on this machine (all checkouts and configurations).

    Stock editors started by concurrent runs bind the same default editor ports, so
    two runs at once produce spurious diagnostics. A named mutex in the logon
    session is shared by every work directory; it is released when the process
    exits, including on a crash (an abandoned mutex is acquired normally).
    """
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateMutexW.restype = wintypes.HANDLE
    kernel.CreateMutexW.argtypes = [ctypes.c_void_p, wintypes.BOOL, wintypes.LPCWSTR]
    kernel.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    kernel.WaitForSingleObject.restype = wintypes.DWORD
    handle = kernel.CreateMutexW(None, False, GATE_MUTEX)
    if not handle:
        return None
    deadline = time.monotonic() + timeout
    announced = False
    while True:
        state = kernel.WaitForSingleObject(handle, 5000)
        if state in (0x0, 0x80):  # WAIT_OBJECT_0, WAIT_ABANDONED
            return handle
        if time.monotonic() > deadline:
            kernel.CloseHandle(wintypes.HANDLE(handle))
            return None
        if not announced:
            print("[rah_gates] waiting for another gate run to finish", flush=True)
            announced = True
