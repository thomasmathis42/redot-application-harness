"""Windows visibility observation helpers for the GPU gate.

The observer watches every process in the observed family (the launcher, its sandbox, the
games and anything they start) for windows that would reach the person: a visible window
that intersects a monitor, or a window that becomes the foreground window.

How it stays honest about what it can and cannot see:

- Identity is a process id plus the process creation time, never a bare pid. The observer
  holds a handle to every family process, which also stops the pid from being reused while
  the observer runs.
- Membership comes from three sources: descent from a registered root (parent links checked
  against creation times), the registered job object when given (`IsProcessInJob`, which
  also covers descendants whose parents already exited), and the process list.
- Every candidate observation (a visible window on a monitor, or a foreground window) is
  recorded with the identity known at event time. Observations whose owner could not be
  classified then stay in the record and are associated again when the observer closes,
  using everything learned since. Observations that still cannot be attributed are
  reported as gaps, never silently dropped.
- Top-level windows, their child windows (a window embedded into another window cannot
  hide from a top-level scan) and system events (show, move, foreground) are all covered.
  Three threads share the work so no slow step delays another: a message loop that only
  handles the out-of-context event hooks, a fast polling scan of top-level windows plus the
  process list, and a slower sweep of child windows. An event can still arrive after its
  window is gone; the event's thread id then tells the owner, and a show event whose window
  could not be read at all is reported as a gap.
- Observations carry a case label so a gate can expect a violation in one scoped case.
"""
from __future__ import annotations

import ctypes
import hashlib
import struct
import subprocess
import sys
import threading
import time
import zlib
from collections import namedtuple
from ctypes import wintypes
from pathlib import Path

FOREGROUND_EVENT = 3
SHOW_EVENT = 0x8002
LOCATION_EVENT = 0x800B

# case, source (poll/event), kind (event id or 0), hwnd, thread id, pid, creation time,
# family member at observation time, foreground, visible (None if unreadable), rect, time,
# and whether the window would have a taskbar button (and an Alt-Tab entry).
Record = namedtuple("Record", "case source kind hwnd tid pid ctime member foreground visible rect stamp taskbar",
                    defaults=(False,))

WS_CHILD = 0x40000000
WS_EX_TOOLWINDOW = 0x80
WS_EX_APPWINDOW = 0x40000


def taskbar_eligible(style, ex_style, owned):
    """Whether a visible top-level window gets a taskbar button: never a child window; always
    with WS_EX_APPWINDOW; otherwise when it has no owner and is not a tool window."""
    if style & WS_CHILD:
        return False
    return bool(ex_style & WS_EX_APPWINDOW) or (not owned and not ex_style & WS_EX_TOOLWINDOW)


def intersects(a, b):
    return a[0] < b[2] and b[0] < a[2] and a[1] < b[3] and b[1] < a[3]


def descendants(root, parents):
    """Pids reachable from `root` through a pid -> parent pid map."""
    family = {root}
    while True:
        expanded = family | {pid for pid, parent in parents.items() if parent in family}
        if expanded == family:
            return family
        family = expanded


def evaluate(records, family, tid_owner, monitors):
    """Classify records. Returns ({case: [problems]}, [unattributed or unreadable records]).

    `family` is a set of (pid, creation time) identities; `tid_owner` maps thread ids to the
    identity that owned them, learned from other observations, and associates records
    whose window was gone before its owner could be read.
    """
    problems = {}
    gaps = []
    for record in records:
        identity = (record.pid, record.ctime) if record.pid and record.ctime is not None else None
        if identity is None:
            identity = tid_owner.get(record.tid)
        if identity is None and not record.member:
            gaps.append(record)
            continue
        if not (record.member or identity in family):
            continue
        found = problems.setdefault(record.case, set())
        if record.foreground:
            found.add("foreground window")
        if record.taskbar:
            found.add("taskbar window")
        if record.visible and record.rect is not None:
            if any(intersects(record.rect, monitor) for monitor in monitors):
                found.add("visible window intersects monitor")
        elif record.visible is None:
            gaps.append(record)  # Shown, then destroyed before its geometry could be read.
    return {case: sorted(found) for case, found in problems.items() if found}, gaps


class ObserverReport:
    def __init__(self, violations, gaps, processes):
        self.violations = violations      # {case: [problem, ...]} for family windows only
        self.gaps = gaps                  # records that could not be attributed or read
        self.processes = processes        # family processes seen

    def problems(self, expected=()):
        """Flat problem strings for every case not listed in `expected`."""
        return [case + ": " + problem if case else problem
                for case, found in sorted(self.violations.items()) if case not in expected for problem in found]


class _Api:
    def __init__(self):
        self.user = ctypes.WinDLL("user32", use_last_error=True)
        self.kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        self.nt = ctypes.WinDLL("ntdll")
        user, kernel = self.user, self.kernel
        H, D = wintypes.HANDLE, wintypes.DWORD
        kernel.OpenProcess.argtypes = [D, wintypes.BOOL, D]
        kernel.OpenProcess.restype = H
        kernel.OpenThread.argtypes = [D, wintypes.BOOL, D]
        kernel.OpenThread.restype = H
        kernel.GetProcessIdOfThread.argtypes = [H]
        kernel.GetProcessIdOfThread.restype = D
        kernel.CloseHandle.argtypes = [H]
        kernel.GetProcessTimes.argtypes = [H] + [ctypes.POINTER(ctypes.c_uint64)] * 4
        kernel.IsProcessInJob.argtypes = [H, H, ctypes.POINTER(wintypes.BOOL)]
        kernel.CreateToolhelp32Snapshot.argtypes = [D, D]
        kernel.CreateToolhelp32Snapshot.restype = H
        self.nt.NtQueryInformationProcess.argtypes = [H, ctypes.c_int, ctypes.c_void_p, wintypes.ULONG, ctypes.c_void_p]
        self.nt.NtQueryInformationProcess.restype = ctypes.c_long
        user.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(D)]
        user.GetWindowThreadProcessId.restype = D
        user.GetWindowRect.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.RECT)]
        user.IsWindowVisible.argtypes = [wintypes.HWND]
        user.GetForegroundWindow.restype = wintypes.HWND
        # GetWindowLongPtrW exists on 64-bit Windows only; GetWindowLongW is the 32-bit name.
        self.get_long = getattr(user, "GetWindowLongPtrW", None) or user.GetWindowLongW
        self.get_long.argtypes = [wintypes.HWND, ctypes.c_int]
        self.get_long.restype = ctypes.c_ssize_t
        user.GetWindow.argtypes = [wintypes.HWND, wintypes.UINT]
        user.GetWindow.restype = wintypes.HWND
        user.UnhookWinEvent.argtypes = [H]
        user.SetWinEventHook.restype = H


class _Process(ctypes.Structure):
    _fields_ = [("size", wintypes.DWORD), ("usage", wintypes.DWORD), ("pid", wintypes.DWORD),
                ("heap", ctypes.c_size_t), ("module", wintypes.DWORD), ("threads", wintypes.DWORD),
                ("parent", wintypes.DWORD), ("priority", ctypes.c_long), ("flags", wintypes.DWORD),
                ("exe", wintypes.WCHAR * 260)]


class _BasicInformation(ctypes.Structure):
    _fields_ = [("status", ctypes.c_void_p), ("peb", ctypes.c_void_p), ("affinity", ctypes.c_void_p),
                ("priority", ctypes.c_void_p), ("pid", ctypes.c_void_p), ("parent", ctypes.c_void_p)]


class WindowObserver:
    """Observe family windows from before the launcher starts until `close()`."""

    def __init__(self):
        self.ready = threading.Event()
        self.stop_event = threading.Event()
        self.lock = threading.RLock()
        self.held = {}          # pid -> (handle, creation time, parent pid); family only
        self.jobs = []          # job handles whose members belong to the family
        self.roots = set()
        self.records = []
        self.seen = set()       # fine-grained keys of recorded sightings
        self.coarse = set()     # one stored sighting per unclassified window (bounds memory)
        self.tid_owner = {}
        self.monitors = []
        self.case = ""
        self.error = None
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()
        if not self.ready.wait(20) or self.error:
            raise RuntimeError("Windows window observer could not start")

    # ---- main-thread interface -------------------------------------------------------

    def set_case(self, label):
        """Label the observations made from now on (for example a case that expects a window)."""
        with self.lock:
            self.case = label

    def set_root(self, pid, job=None):
        """Register a family root. `job` is an optional job handle that contains the family."""
        with self.lock:
            if job and job not in self.jobs:
                self.jobs.append(job)
        if not self._hold_chain(pid, root=True):
            raise RuntimeError("observed root process is not available")

    def forget_job(self, job):
        """Stop using a job handle (call before closing it; handle values can be reused)."""
        with self.lock:
            if job in self.jobs:
                self.jobs.remove(job)

    def close(self):
        self.stop_event.set()
        self.thread.join(20)
        if self.thread.is_alive() or self.error:
            raise RuntimeError("Windows window observer failed")
        with self.lock:
            if not self.roots or not self.monitors:
                raise RuntimeError("Windows window observer lacks process or monitor data")
            family = {(pid, info[1]) for pid, info in self.held.items()}
            violations, gaps = evaluate(self.records, family, self.tid_owner, self.monitors)
            processes = len(self.held)
            for handle, _ctime, _parent in self.held.values():
                self.api.kernel.CloseHandle(handle)
            self.held.clear()
        return ObserverReport(violations, gaps, processes)

    # ---- process identity ------------------------------------------------------------

    def _process_info(self, pid):
        """(handle, creation time, parent pid) for a live pid, or None."""
        kernel = self.api.kernel
        handle = kernel.OpenProcess(0x1000 | 0x100000, False, pid)  # QUERY_LIMITED | SYNCHRONIZE
        if not handle:
            return None
        times = [ctypes.c_uint64() for _ in range(4)]
        info = _BasicInformation()
        if not kernel.GetProcessTimes(handle, *[ctypes.byref(t) for t in times]) or \
                self.api.nt.NtQueryInformationProcess(handle, 0, ctypes.byref(info), ctypes.sizeof(info), None) != 0:
            kernel.CloseHandle(handle)
            return None
        return handle, times[0].value, info.parent or 0

    def _in_job(self, handle):
        with self.lock:
            jobs = tuple(self.jobs)
        for job in jobs:
            result = wintypes.BOOL()
            if self.api.kernel.IsProcessInJob(handle, job, ctypes.byref(result)) and result.value:
                return True
        return False

    def _hold_chain(self, pid, root=False):
        """Hold `pid` and its ancestors up to the family when the process belongs to it.

        Returns the (creation time, member) pair through `_classify`; a root is always a member.
        """
        ctime, member = self._classify(pid, root=root)
        return member

    def _classify(self, pid, root=False):
        """(creation time or None, family member?) for a pid; adopts the chain when a member."""
        with self.lock:
            if pid in self.held:
                return self.held[pid][1], True
        chain = []
        member = root
        current = pid
        for _ in range(32):
            with self.lock:
                if current in self.held:
                    member = True
                    break
            info = self._process_info(current)
            if info is None:
                break
            if chain and info[1] > chain[-1][1][1]:
                self.api.kernel.CloseHandle(info[0])  # Created after its supposed child: pid reuse.
                break
            chain.append((current, info))
            if root and len(chain) == 1:
                break
            if self._in_job(info[0]):
                member = True
                break
            if not info[2]:
                break
            with self.lock:
                parent = self.held.get(info[2])
            if parent is not None and parent[1] <= info[1]:
                member = True
                break
            current = info[2]
        ctime = chain[0][1][1] if chain and chain[0][0] == pid else None
        with self.lock:
            for number, info in chain:
                if member and number not in self.held:
                    self.held[number] = info
                else:
                    self.api.kernel.CloseHandle(info[0])
            if root and pid in self.held:
                self.roots.add(pid)
        return ctime, member

    def _thread_owner(self, tid):
        if not tid:
            return None
        handle = self.api.kernel.OpenThread(0x800, False, tid)  # THREAD_QUERY_LIMITED_INFORMATION
        if not handle:
            return None
        try:
            return self.api.kernel.GetProcessIdOfThread(handle) or None
        finally:
            self.api.kernel.CloseHandle(handle)

    # ---- observer thread -------------------------------------------------------------

    def _run(self):
        try:
            self._observe()
        except BaseException:
            self.error = True
            self.ready.set()

    def _taskbar(self, hwnd):
        """Whether `hwnd` (visible) would have a taskbar button, from its styles and owner."""
        api = self.api
        style = api.get_long(hwnd, -16) & 0xFFFFFFFF      # GWL_STYLE
        ex_style = api.get_long(hwnd, -20) & 0xFFFFFFFF   # GWL_EXSTYLE
        return taskbar_eligible(style, ex_style, bool(api.user.GetWindow(hwnd, 4)))  # GW_OWNER

    def family_taskbar_check(self):
        """(visible family top-level windows, how many of them have a taskbar button) right now.

        A positive control for the taskbar check: the hidden sandbox window is visible (off the
        desktop), so a GPU sandbox must yield at least one window here, and none eligible."""
        user = self.api.user
        enumproc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
        found = [0, 0]
        with self.lock:
            family = set(self.held)

        @enumproc
        def window(hwnd, _data):
            if user.IsWindowVisible(hwnd):
                pid = wintypes.DWORD()
                user.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
                if pid.value in family:
                    found[0] += 1
                    found[1] += int(self._taskbar(hwnd))
            return True

        if not user.EnumWindows(window, 0):
            raise RuntimeError("window enumeration failed")
        return found[0], found[1]

    def _record(self, hwnd, source, kind, tid, pid, foreground, rect, visible, taskbar=False):
        with self.lock:
            case = self.case
            key = (case, hwnd, tid, kind if visible is None else 0, rect, foreground, visible, taskbar)
            coarse = (case, hwnd, tid, foreground, visible, taskbar)
            if key in self.seen or coarse in self.coarse:
                return
            self.seen.add(key)
        pid = pid or self._thread_owner(tid)
        ctime, member = (None, False)
        if pid:
            ctime, member = self._classify(pid)
        with self.lock:
            if not member:
                self.coarse.add(coarse)  # Kept for association at close; one sighting is enough.
            if pid and ctime is not None and tid:
                self.tid_owner[tid] = (pid, ctime)
            self.records.append(Record(case, source, kind, hwnd, tid, pid, ctime, member,
                                       foreground, visible, rect, time.time(), taskbar))

    def _look(self, hwnd, source, kind=0, event_tid=None, foreground_hwnd=None):
        """Record `hwnd` if it is foreground, visible on a monitor, visible with a taskbar button
        (wherever it is), or shown and gone.

        Geometry is read first and with as few calls as possible: for an event the window may
        be destroyed within milliseconds, and the owner is read only for candidates.
        """
        user = self.api.user
        foreground = kind == FOREGROUND_EVENT or (foreground_hwnd if foreground_hwnd is not None
                                                   else user.GetForegroundWindow()) == hwnd
        visible = bool(user.IsWindowVisible(hwnd))
        rect_value = wintypes.RECT()
        if visible or foreground or kind == SHOW_EVENT:
            if user.GetWindowRect(hwnd, ctypes.byref(rect_value)):
                rect = (rect_value.left, rect_value.top, rect_value.right, rect_value.bottom)
            elif kind == SHOW_EVENT:
                rect, visible = None, None  # Shown, then destroyed before it could be read.
            else:
                return
        else:
            return
        taskbar = bool(visible) and self._taskbar(hwnd)
        if visible is not None and not foreground and not taskbar and not (
                visible and any(intersects(rect, monitor) for monitor in self.monitors)):
            return
        pid_out = wintypes.DWORD()
        tid = user.GetWindowThreadProcessId(hwnd, ctypes.byref(pid_out)) or event_tid or 0
        self._record(hwnd, source, kind, tid, pid_out.value or None, foreground, rect, visible, taskbar)

    def _event_loop(self, started):
        """Own thread: out-of-context hooks need a message loop that is never busy elsewhere."""
        user, kernel = self.api.user, self.api.kernel
        eventproc = ctypes.WINFUNCTYPE(None, wintypes.HANDLE, wintypes.DWORD, wintypes.HWND, ctypes.c_long,
                                       ctypes.c_long, wintypes.DWORD, wintypes.DWORD)
        user.SetWinEventHook.argtypes = [wintypes.DWORD, wintypes.DWORD, wintypes.HMODULE, eventproc,
                                         wintypes.DWORD, wintypes.DWORD, wintypes.DWORD]
        user.PostThreadMessageW.argtypes = [wintypes.DWORD, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]

        @eventproc
        def event(_hook, kind, hwnd, object_id, child_id, thread, _stamp):
            if object_id != 0 or child_id != 0 or not hwnd:
                return
            try:
                self._look(hwnd, "event", kind, thread)
            except Exception:
                self.error = True

        hooks = [user.SetWinEventHook(lo, hi, None, event, 0, 0, 0)
                 for lo, hi in ((FOREGROUND_EVENT, FOREGROUND_EVENT), (SHOW_EVENT, SHOW_EVENT), (LOCATION_EVENT, LOCATION_EVENT))]
        user.PeekMessageW(ctypes.byref(wintypes.MSG()), None, 0, 0, 0)  # Creates this thread's queue.
        started.append(kernel.GetCurrentThreadId() if all(hooks) else 0)
        self.event_started.set()
        if not all(hooks):
            for hook in hooks:
                if hook:
                    user.UnhookWinEvent(hook)
            return
        try:
            message = wintypes.MSG()
            while user.GetMessageW(ctypes.byref(message), None, 0, 0) > 0:
                user.TranslateMessage(ctypes.byref(message))
                user.DispatchMessageW(ctypes.byref(message))
        finally:
            for hook in hooks:
                if not user.UnhookWinEvent(hook):
                    self.error = True

    def _child_loop(self):
        """Own thread: sweep child windows of visible top-level windows a few times a second."""
        user = self.api.user
        enumproc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
        user.EnumChildWindows.argtypes = [wintypes.HWND, enumproc, wintypes.LPARAM]
        foreground = [None]

        @enumproc
        def child(hwnd, _data):
            self._look(hwnd, "poll", foreground_hwnd=foreground[0])
            return True

        @enumproc
        def top(hwnd, _data):
            if user.IsWindowVisible(hwnd):
                user.EnumChildWindows(hwnd, child, 0)
            return True

        while not self.stop_event.is_set():
            foreground[0] = user.GetForegroundWindow()
            if not user.EnumWindows(top, 0):
                self.error = True
                return
            self.stop_event.wait(0.2)

    def _observe(self):
        api = self.api = _Api()
        user, kernel = api.user, api.kernel
        enumproc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
        monitorproc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HMONITOR, wintypes.HDC,
                                         ctypes.POINTER(wintypes.RECT), wintypes.LPARAM)
        state = {"foreground": None, "previous": set()}

        @monitorproc
        def monitor(_monitor, _dc, rect, _data):
            r = rect.contents
            self.monitors.append((r.left, r.top, r.right, r.bottom))
            return True

        @enumproc
        def window(hwnd, _data):
            self._look(hwnd, "poll", foreground_hwnd=state["foreground"])
            return True

        def snapshot():
            """Adopt new processes whose parent is in the family or that sit in a family job."""
            handle = kernel.CreateToolhelp32Snapshot(2, 0)
            if handle in (None, wintypes.HANDLE(-1).value):
                raise RuntimeError("process snapshot failed")
            entries = []
            try:
                entry = _Process()
                entry.size = ctypes.sizeof(entry)
                ok = kernel.Process32FirstW(handle, ctypes.byref(entry))
                if not ok:
                    raise RuntimeError("process enumeration failed")
                while ok:
                    entries.append((entry.pid, entry.parent))
                    ok = kernel.Process32NextW(handle, ctypes.byref(entry))
            finally:
                kernel.CloseHandle(handle)
            current = {pid for pid, _parent in entries}
            new = current - state["previous"]
            state["previous"] = current
            changed = True
            while changed:
                changed = False
                for pid, parent in entries:
                    with self.lock:
                        candidate = pid not in self.held and (parent in self.held or (pid in new and self.jobs))
                    if candidate and self._classify(pid)[1]:
                        changed = True

        def scan():
            snapshot()
            state["foreground"] = user.GetForegroundWindow()
            if not user.EnumWindows(window, 0):
                raise RuntimeError("window enumeration failed")

        kernel.Process32FirstW.argtypes = [wintypes.HANDLE, ctypes.POINTER(_Process)]
        kernel.Process32NextW.argtypes = [wintypes.HANDLE, ctypes.POINTER(_Process)]
        if not user.EnumDisplayMonitors(None, None, monitor, 0) or not self.monitors:
            raise RuntimeError("monitor enumeration failed")
        started = []
        self.event_started = threading.Event()
        events = threading.Thread(target=self._event_loop, args=(started,), daemon=True)
        events.start()
        if not self.event_started.wait(10) or not started or not started[0]:
            raise RuntimeError("window event hook failed")
        children = threading.Thread(target=self._child_loop, daemon=True)
        children.start()
        try:
            scan()
            self.ready.set()
            while not self.stop_event.is_set():
                scan()
                time.sleep(0.002)
            scan()  # One last scan so nothing shown at the very end is missed.
        finally:
            user.PostThreadMessageW(started[0], 0x12, 0, 0)  # WM_QUIT ends the event thread's loop.
            events.join(10)
            children.join(10)
            if events.is_alive() or children.is_alive():
                self.error = True


HELPER = Path(__file__).with_name("rah_gpu_helper.py")


def negative_selftests(observer, launch):
    """Prove the observer flags a brief on-monitor window and a brief foreground steal.

    `launch(cmd)` starts a command inside a fresh job and returns (process, job handle,
    close function). Each helper is a descendant of the registered root, shows a window
    for about 50 ms, and exits. The tiny helper windows are the only deliberate windows.
    A control that stays off the desktop must not be flagged.
    """
    problems = []
    plan = (("selftest-window", "window"), ("selftest-foreground", "foreground"),
            ("selftest-orphan", "orphan-window"), ("selftest-control", "offscreen"))
    for case, mode in plan:
        process, job, close = launch([sys.executable, "-I", str(HELPER), "spawn", mode, "70"])
        observer.set_case(case)
        try:
            observer.set_root(process.pid, job)
            code = process.wait(timeout=60)
        except Exception as error:  # noqa: BLE001
            problems.append(f"{case}: helper failed to run ({type(error).__name__})")
            code = None
        finally:
            observer.forget_job(job)
            close()
            time.sleep(0.1)
            observer.set_case("")
        if code not in (None, 0):
            problems.append(f"{case}: helper exited with {code}")
    return problems


def expect_selftests(report):
    """Problems for the negative self-test cases of a finished report."""
    problems = []
    for case, expected in (("selftest-window", "visible window intersects monitor"),
                           ("selftest-foreground", "foreground window"),
                           ("selftest-orphan", "visible window intersects monitor")):
        if expected not in report.violations.get(case, []):
            problems.append(f"observer missed the {case.split('-', 1)[1]} self-test ({expected})")
    if report.violations.get("selftest-control"):
        problems.append("observer flagged the off-desktop control window")
    return problems


def decode_png(path):
    """Decode an 8-bit PNG: {width, height, channels, rows (bytes per row), sha256}."""
    data = path.read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("screenshot is not a PNG")
    pos = 8
    chunks = []
    width = height = channels = None
    kind = b""
    while pos + 12 <= len(data):
        size = struct.unpack_from(">I", data, pos)[0]
        kind = data[pos + 4:pos + 8]
        payload = data[pos + 8:pos + 8 + size]
        if len(payload) != size or pos + size + 12 > len(data):
            raise ValueError("truncated PNG")
        crc = struct.unpack_from(">I", data, pos + size + 8)[0]
        if zlib.crc32(kind + payload) != crc:
            raise ValueError("invalid PNG checksum")
        if kind == b"IHDR":
            width, height, depth, color, compression, filtering, interlace = struct.unpack(">IIBBBBB", payload)
            channels = {0: 1, 2: 3, 4: 2, 6: 4}.get(color)
            if not width or not height or depth != 8 or not channels or compression or filtering or interlace:
                raise ValueError("unsupported PNG format")
        if kind == b"IDAT":
            chunks.append(payload)
        pos += size + 12
        if kind == b"IEND":
            break
    if not channels or not chunks or kind != b"IEND":
        raise ValueError("incomplete PNG")
    raw = zlib.decompress(b"".join(chunks))
    stride = width * channels
    if len(raw) != (stride + 1) * height:
        raise ValueError("invalid PNG data length")
    prior = bytearray(stride)
    rows = []
    for y in range(height):
        offset = y * (stride + 1)
        filter_type = raw[offset]
        row = bytearray(raw[offset + 1:offset + 1 + stride])
        for x in range(stride):
            left = row[x - channels] if x >= channels else 0
            up = prior[x]
            upper_left = prior[x - channels] if x >= channels else 0
            if filter_type == 1:
                row[x] = (row[x] + left) & 255
            elif filter_type == 2:
                row[x] = (row[x] + up) & 255
            elif filter_type == 3:
                row[x] = (row[x] + ((left + up) // 2)) & 255
            elif filter_type == 4:
                base = left + up - upper_left
                distances = (abs(base - left), abs(base - up), abs(base - upper_left))
                predictor = (left, up, upper_left)[distances.index(min(distances))]
                row[x] = (row[x] + predictor) & 255
            elif filter_type != 0:
                raise ValueError("invalid PNG filter")
        rows.append(bytes(row))
        prior = row
    return {"width": width, "height": height, "channels": channels, "rows": rows,
            "sha256": hashlib.sha256(data).hexdigest()}


def pixel(image, x, y):
    """The (r, g, b) value at (x, y); gray images repeat their single channel."""
    channels = image["channels"]
    row = image["rows"][y]
    value = row[x * channels:x * channels + channels]
    return (value[0],) * 3 if channels < 3 else tuple(value[:3])


def inspect_png(path):
    image = decode_png(path)
    first = None
    nonblank = False
    channels = image["channels"]
    for row in image["rows"]:
        for x in range(0, len(row), channels):
            value = row[x:x + channels]
            if first is None:
                first = value
            elif value != first:
                nonblank = True
                break
        if nonblank:
            break
    return {"width": image["width"], "height": image["height"], "sha256": image["sha256"], "nonblank": nonblank}
