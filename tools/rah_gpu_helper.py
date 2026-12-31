"""Tiny short-lived window helpers for the GPU observer's negative self-tests (Windows only).

Usage (run by tools/rah_gpu.py, never by hand on a screen you are using):

    rah_gpu_helper.py spawn <mode> <ms>   start the real helper as a child process and wait
    rah_gpu_helper.py <mode> <ms>         show one 8x8 window for <ms> milliseconds, then exit

Modes:
    window          8x8, almost fully transparent, no activation, bottom-right corner of the
                    primary monitor
    foreground      8x8 off the desktop, but made the foreground window
    orphan-window   like `window`, started through an intermediate process that exits at once
    offscreen       8x8 off the desktop, no activation (a control that must not be flagged)

Exit code 0 means the helper did what the mode says; 3 means Windows refused the foreground.
"""
import ctypes
import subprocess
import sys
import time
from ctypes import wintypes


def _show(mode, milliseconds):
    user = ctypes.WinDLL("user32", use_last_error=True)
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    user.CreateWindowExW.argtypes = [wintypes.DWORD, wintypes.LPCWSTR, wintypes.LPCWSTR, wintypes.DWORD,
                                     ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int, wintypes.HWND,
                                     wintypes.HMENU, wintypes.HINSTANCE, wintypes.LPVOID]
    user.CreateWindowExW.restype = wintypes.HWND
    user.GetForegroundWindow.restype = wintypes.HWND
    user.SetForegroundWindow.argtypes = [wintypes.HWND]
    user.ShowWindow.argtypes = [wintypes.HWND, ctypes.c_int]
    user.DestroyWindow.argtypes = [wintypes.HWND]
    user.SetLayeredWindowAttributes.argtypes = [wintypes.HWND, wintypes.DWORD, ctypes.c_ubyte, wintypes.DWORD]
    user.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    user.AttachThreadInput.argtypes = [wintypes.DWORD, wintypes.DWORD, wintypes.BOOL]
    user.BringWindowToTop.argtypes = [wintypes.HWND]
    foreground = mode == "foreground"
    if mode in ("window", "orphan-window"):
        x, y = user.GetSystemMetrics(0) - 8, user.GetSystemMetrics(1) - 8
    else:
        x = user.GetSystemMetrics(76) + user.GetSystemMetrics(78) + 256
        y = 0
    # WS_POPUP; layered + tool window, and no activation unless the mode needs the foreground.
    extended = 0x80000 | 0x80 | (0 if foreground else 0x08000000)
    hwnd = user.CreateWindowExW(extended, "STATIC", "rah-observer-selftest", 0x80000000, x, y, 8, 8,
                                None, None, None, None)
    if not hwnd:
        return 4
    try:
        user.SetLayeredWindowAttributes(hwnd, 0, 1, 2)  # LWA_ALPHA with alpha 1/255
        user.ShowWindow(hwnd, 5 if foreground else 4)  # SW_SHOW / SW_SHOWNOACTIVATE
        code = 0
        if foreground:
            current = kernel.GetCurrentThreadId()
            owner = user.GetWindowThreadProcessId(user.GetForegroundWindow(), None)
            attached = bool(owner and owner != current and user.AttachThreadInput(current, owner, True))
            try:
                user.BringWindowToTop(hwnd)
                user.SetForegroundWindow(hwnd)
            finally:
                if attached:
                    user.AttachThreadInput(current, owner, False)
            if user.GetForegroundWindow() != hwnd:
                code = 3
        time.sleep(milliseconds / 1000.0)
        return code
    finally:
        user.DestroyWindow(hwnd)


def main(argv):
    if len(argv) >= 4 and argv[1] == "spawn":
        mode, milliseconds = argv[2], argv[3]
        time.sleep(0.5)  # The observer registers this process as its root meanwhile.
        if mode == "orphan-window":
            # The intermediate exits at once; the window comes from a descendant whose
            # parent is gone by then, so only the job (not ancestry) still ties it to the root.
            subprocess.run([sys.executable, "-I", argv[0], "relay", "window", milliseconds], check=True)
            time.sleep(1.5)
            return 0
        return subprocess.run([sys.executable, "-I", argv[0], mode, milliseconds]).returncode
    if len(argv) >= 4 and argv[1] == "relay":
        subprocess.Popen([sys.executable, "-I", argv[0], "delayed", argv[2], argv[3]])
        return 0
    if len(argv) >= 4 and argv[1] == "delayed":
        time.sleep(0.6)
        return _show(argv[2], int(argv[3]))
    if len(argv) >= 3:
        return _show(argv[1], int(argv[2]))
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
