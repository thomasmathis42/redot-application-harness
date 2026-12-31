"""Playtest (M4) gate: bounded game timelines, probes, termination and containment."""

from __future__ import annotations

from argparse import Namespace
from ctypes import wintypes
from pathlib import Path
import ctypes
import json
import math
import time

import rah_build  # noqa: E402
import rah_check
import rah_run

from .common import MCPClient, canonical, fresh_fixture, initialize, record, start_client
from .protocol import protocol_error_code, protocol_error_details, protocol_has_path, protocol_snapshot


class PlaytestFailure(RuntimeError):
    """Fixed gate diagnostics only; never construct from server or system text."""


def playtest_job_pids(c: MCPClient) -> set[int]:
    """Query our containment job, never unrelated editors on the machine."""
    class Pids(ctypes.Structure):
        _fields_ = [("assigned", wintypes.DWORD), ("count", wintypes.DWORD),
                    ("pids", ctypes.c_size_t * 256)]
    info = Pids()
    if not c.job.api.QueryInformationJobObject(c.job.handle, 3, ctypes.byref(info),
                                               ctypes.sizeof(info), None):
        raise PlaytestFailure("playtest process inventory unavailable")
    if info.assigned > 256 or info.count > 256:
        raise PlaytestFailure("playtest process inventory overflow")
    return set(info.pids[:info.count])


def playtest_process_args(pid: int) -> list[str]:
    """Read a live child's command line without writing machine values to a report."""
    api = ctypes.WinDLL("kernel32", use_last_error=True)
    api.OpenProcess.argtypes, api.OpenProcess.restype = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD], wintypes.HANDLE
    api.CloseHandle.argtypes = [wintypes.HANDLE]
    handle = api.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
    if not handle:
        raise PlaytestFailure("playtest process arguments unavailable")
    try:
        query = ctypes.WinDLL("ntdll").NtQueryInformationProcess
        query.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.ULONG,
                          ctypes.POINTER(wintypes.ULONG)]
        query.restype = ctypes.c_long
        size = wintypes.ULONG()
        query(handle, 60, None, 0, ctypes.byref(size))  # ProcessCommandLineInformation
        if not 0 < size.value <= 131072:
            raise PlaytestFailure("playtest process arguments unavailable")
        buffer = ctypes.create_string_buffer(size.value)
        if query(handle, 60, buffer, size, ctypes.byref(size)) != 0:
            raise PlaytestFailure("playtest process arguments unavailable")
        class UnicodeString(ctypes.Structure):
            _fields_ = [("length", ctypes.c_ushort), ("maximum", ctypes.c_ushort),
                        ("text", ctypes.c_void_p)]
        value = UnicodeString.from_buffer(buffer)
        command = ctypes.wstring_at(value.text, value.length // 2)
        shell = ctypes.WinDLL("shell32")
        shell.CommandLineToArgvW.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(ctypes.c_int)]
        shell.CommandLineToArgvW.restype = ctypes.POINTER(wintypes.LPWSTR)
        count = ctypes.c_int()
        argv = shell.CommandLineToArgvW(command, ctypes.byref(count))
        if not argv:
            raise PlaytestFailure("playtest process arguments unavailable")
        try:
            return list(argv[:count.value])
        finally:
            api.LocalFree.argtypes = [ctypes.c_void_p]
            api.LocalFree(argv)
    finally:
        api.CloseHandle(handle)


def playtest_args_valid(args: list[str], duration: float = 5, fps: int = 60,
                        run_id: str | None = None, physics_fps: int = 60) -> bool:
    def option(name):
        if args.count(name) != 1:
            return None
        i = args.index(name) + 1
        return args[i] if i < len(args) else None
    # Headless and Dummy are the observable proxy for no game window or audio.
    return (args.count("--headless") == 1 and option("--audio-driver") == "Dummy"
            and option("--fixed-fps") == str(fps)
            and option("--quit-after") == str(max(2, math.ceil(math.ceil(duration * physics_fps) * fps / physics_fps) + 2))
            and bool(option("--rah-game"))
            and (run_id is None or option("--rah-game") == run_id)
            and args.count("--skip-breakpoints") == 1 and args.count("--ignore-error-breaks") == 1
            and not any(a.startswith(("--audio-driver=", "--fixed-fps=", "--quit-after=", "--rah-game=")) for a in args)
            and not any(a in args for a in ("-d", "--debug", "--", "--windowed", "-w",
                                           "--fullscreen", "-f", "--display-driver")))


def playtest_require(ok: bool, label: str) -> None:
    if not ok:
        raise PlaytestFailure(label)


def playtest_motion(data: dict, events: list[dict], frames: list[int], physics_fps: int = 60) -> None:
    rows = [r for r in playtest_rows(data) if "Player:position:x" in r["values"]]
    playtest_require([r["frame"] for r in rows] == frames, "position cadence differs")
    for row in rows:
        playtest_require(abs(row["t"] - row["frame"] / physics_fps) < 1e-6, "position sample time differs")
        held = {"move_left": False, "move_right": False}
        displacement = 0
        for frame in range(row["frame"]):
            for event in events:
                if math.floor(event["t"] * physics_fps + 0.5) == frame:
                    held[event["action"]] = event.get("pressed", True)
            displacement += (int(held["move_right"]) - int(held["move_left"])) * 200 / physics_fps
        x = row["values"]["Player:position:x"]
        playtest_require(type(x) in (float, int) and math.isfinite(x)
                         and abs(x - displacement) <= 0.5, "fixture displacement differs")


def playtest_terminal(data: dict, frames: int, reason: str, counters=(), physics_fps: int = 60) -> None:
    playtest_require(data.get("ended_by") == reason and data.get("frames") == frames
                     and type(data.get("seconds")) in (int, float)
                     and abs(data["seconds"] - frames / physics_fps) < 1e-6,
                     "terminal frame or time differs")
    rows = playtest_rows(data)
    playtest_require(rows[-1]["frame"] == frames, "final sample missing")
    for path in counters:
        playtest_require(rows[-1]["values"].get(path) == frames, "fixture counter differs")


def playtest_transition(data: dict, outcome: str, physics_fps: int = 60) -> None:
    rows = [r for r in playtest_rows(data) if "GameState.result" in r["values"]]
    frame = data["frames"]
    playtest_require([r["frame"] for r in rows] == list(range(frame + 1)),
                     "outcome cadence differs")
    playtest_require(all(r["values"]["GameState.result"] == "" for r in rows[:-1])
                     and rows[-1]["values"]["GameState.result"] == outcome,
                     "outcome termination late")
    playtest_terminal(data, frame, "until", physics_fps=physics_fps)


def playtest_trace(data: dict | None, records: list[dict], pid: int, run_id: str,
                   invalid: bool = False) -> None:
    ready = [r for r in records if r.get("msg") == "rah:ready"]
    playtest_require(len(ready) == 1 and ready[0].get("data") == [run_id, pid],
                     "run startup identity differs")
    session = ready[0].get("session")
    playtest_require(type(session) is int and session >= 0, "debug session missing")
    own = [r for r in records if r.get("session") == session]
    playtest_require(any(r.get("msg") == "set_pid" and r.get("data") == [pid] for r in own),
                     "debug process identity differs")
    messages = [r for r in own if r.get("msg", "").startswith("rah:")
                and r.get("msg") not in ("rah:started", "rah:stopped")]
    playtest_require(all(isinstance(r.get("data"), list) and len(r["data"]) == 2
                         and r["data"][0] == run_id for r in messages), "stale debug messages")
    lines = []
    for r in own:
        if r.get("msg") == "output" and isinstance(r.get("data"), list) and r["data"]:
            output = r["data"][0]
            if isinstance(output, dict) and output.get("type") == "PackedStringArray":
                text = output.get("text", "")
                playtest_require(text.startswith("PackedStringArray(") and text.endswith(")"),
                                 "fixture output malformed")
                output = json.loads("[" + text[len("PackedStringArray("):-1] + "]")
            playtest_require(isinstance(output, list) and all(isinstance(v, str) for v in output),
                             "fixture output malformed")
            lines.extend(output)
    playtest_require("RAH_FIXTURE_START" in lines, "fixture startup missing")
    if invalid:
        playtest_require([r["msg"] for r in messages] == ["rah:ready", "rah:invalid"]
                         and not any("RAH_FIXTURE_PHYSICS" in line for line in lines),
                         "physics preceded validation")
        return
    playtest_require(data.get("run_id") == run_id, "response run identity differs")
    raw = []
    for r in messages:
        if r["msg"] != "rah:probe":
            continue
        row = r["data"][1]
        if raw and raw[-1]["frame"] == row["frame"]:
            raw[-1]["values"].update(row["values"])
        else:
            raw.append({**row, "values": dict(row["values"])})
    playtest_require(json.dumps(data.get("probes"), sort_keys=True, allow_nan=False)
                     == json.dumps(raw, sort_keys=True, allow_nan=False), "returned probes differ from game")
    playtest_require("RAH_FIXTURE_PHYSICS 1" in lines, "fixture physics evidence missing")
    if data.get("ended_by") in ("timeout", "stopped"):
        playtest_require(not any(r["msg"] in ("rah:finished", "rah:exiting")
                                 and r["data"][1].get("ended_by") != data["ended_by"] for r in messages),
                         "natural termination relabelled")


def playtest_intervention(data: dict, reason: str, elapsed: float, timeout: float,
                          progress: bool) -> None:
    playtest_require(data.get("ended_by") == reason and progress
                     and type(data.get("frames")) is int and 0 < data["frames"] < 36000,
                     "intervention cause unproved")
    if reason == "timeout":
        playtest_require(timeout <= elapsed <= timeout + 12, "timeout wall clock differs")


def playtest_exit(data: dict, actual: int, expected: int | None = None) -> None:
    playtest_require(type(data.get("exit_code")) is int and data["exit_code"] == actual
                     and (expected is None or actual == expected), "process exit code differs")


class PlaytestProcess:
    """Retain a handle across exit to inspect the actual process code."""
    def __init__(self, pid):
        self.api = ctypes.WinDLL("kernel32", use_last_error=True)
        self.api.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
        self.api.OpenProcess.restype = wintypes.HANDLE
        self.api.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
        self.api.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
        self.api.CloseHandle.argtypes = [wintypes.HANDLE]
        self.handle = self.api.OpenProcess(0x100000 | 0x1000, False, pid)
        playtest_require(bool(self.handle), "game handle unavailable")

    def exit_code(self):
        playtest_require(self.api.WaitForSingleObject(self.handle, 0) == 0,
                         "game process survived result")
        code = wintypes.DWORD()
        playtest_require(bool(self.api.GetExitCodeProcess(self.handle, ctypes.byref(code))),
                         "game exit code unavailable")
        return code.value

    def close(self):
        self.api.CloseHandle(self.handle)


def playtest_reply(reply: dict) -> dict:
    result = reply.get("result", {})
    data = result.get("structuredContent")
    if "error" in reply or result.get("isError") is True or not isinstance(data, dict):
        raise PlaytestFailure("playtest tool call failed")
    return data


def playtest_rows(data: dict) -> list[dict]:
    """Retain exactly the contract's probe fields, with no rounding or tolerance."""
    rows = data.get("probes")
    if not isinstance(rows, list) or not rows:
        raise PlaytestFailure("playtest probe rows missing")
    for row in rows:
        if (not isinstance(row, dict) or not {"t", "frame", "values"} <= row.keys()
                or type(row["frame"]) is not int or row["frame"] < 0
                or type(row["t"]) not in (int, float) or not 0 <= row["t"] <= 600
                or not isinstance(row["values"], dict)):
            raise PlaytestFailure("playtest probe row malformed")
    return [{key: row[key] for key in ("t", "frame", "values")} for row in rows]


def playtest_exchange(c: MCPClient, baseline: set[int], arguments: dict,
                      interrupt: str | None = None, physics_fps: int = 60) -> tuple[dict, dict | None]:
    """Single reader retains control, trace and run replies in either order."""
    mark = playtest_reply(c.request("tools/call", {"name": "debug_mark",
                          "arguments": {"label": "playtest start"}}))
    cursor = mark["seq"]
    started = time.monotonic()
    request_id = c.send("tools/call", {"name": "game_run", "arguments": arguments})
    replies, observed, records = {}, {}, []
    control_id = trace_id = blocked_id = None
    allowed_ids = {}
    allowed_seen = set()
    progress = False
    progress_before_response = False
    final_trace = False
    if interrupt == "queued-run":
        # Refuse the queued call after completion without launching an unobserved second child.
        control_id = c.send("tools/call", {"name": "game_run", "arguments": {"duration": 0}})
    deadline = started + 90
    try:
        while time.monotonic() < deadline:
            live = playtest_job_pids(c) if not observed else baseline | observed.keys()
            playtest_require(baseline <= live, "sandbox process disappeared")
            for pid in live - baseline - observed.keys():
                args = playtest_process_args(pid)
                playtest_require(playtest_args_valid(args, arguments.get("duration", 5),
                                 arguments.get("fps", physics_fps), physics_fps=physics_fps), "game launch arguments differ")
                observed[pid] = (args, PlaytestProcess(pid))
            if trace_id is None:
                trace_id = c.send("tools/call", {"name": "debug_read", "arguments": {
                    "since": cursor, "limit": 512, "messages": ["set_pid", "output", "rah:ready",
                    "rah:configured", "rah:probe", "rah:invalid", "rah:finished", "rah:exiting"]
                    + (["rah:tick"] if arguments.get("duration", 5) < 600 else [])}})
            reply = c.wait_for(lambda m: m.get("id") in {request_id, control_id, trace_id, blocked_id} | allowed_ids.keys(), 0.01)
            if reply is None:
                continue
            rid = reply["id"]
            if rid == request_id:
                # No grace interval: containment is checked at the first receipt.
                playtest_require(playtest_job_pids(c) == baseline, "game process survived result")
                for _, process in observed.values():
                    process.exit_code()
                replies[rid] = reply
                elapsed = time.monotonic() - started
                progress_before_response = progress
                # Always request a final drain after receiving the run reply.
                final_trace = False
            elif rid == blocked_id:
                playtest_require(request_id in replies, "non-listed read answered during run")
                playtest_reply(reply)
                replies[rid] = reply
            elif rid in allowed_ids:
                playtest_require(request_id not in replies, "allowed call waited for run completion")
                if allowed_ids[rid] == "ping":
                    playtest_require(reply.get("result") == {}, "ping failed during run")
                else:
                    playtest_reply(reply)
                allowed_seen.add(rid)
            elif rid == control_id:
                if interrupt == "queued-run":
                    playtest_require(request_id in replies, "non-listed game_run answered during run")
                else:
                    playtest_require(playtest_job_pids(c) == baseline, "game process survived stop reply")
                replies[rid] = reply
            elif rid == trace_id:
                trace = playtest_reply(reply)
                playtest_require(trace.get("truncated") is False, "debug ring records evicted before drain")
                playtest_require(not trace.get("encoder_truncated", False), "debug trace encoder truncated")
                records.extend(trace["records"])
                cursor = trace["next"]
                trace_id = None
                progress = any(r["msg"] == "rah:probe" and r["data"][1]["frame"] > 0 for r in records)
                if interrupt == "allow-list" and progress and blocked_id is None:
                    playtest_require(request_id not in replies, "run finished before allow-list check")
                    blocked_id = c.send("tools/call", {"name": "config_warnings",
                                                     "arguments": {"path": "res://main.tscn"}})
                    allowed_ids[c.send("ping", {})] = "ping"
                    for name in ("host_info", "log_read", "transaction_list", "handoff_status"):
                        allowed_ids[c.send("tools/call", {"name": name, "arguments": {}})] = name
                if interrupt == "stop-after-finish" and control_id is None and any(
                        r["msg"] == "rah:finished" for r in records):
                    control_id = c.send("tools/call", {"name": "game_stop", "arguments": {}})
                if interrupt == "allow-list" and allowed_ids and allowed_seen == allowed_ids.keys() and control_id is None:
                    control_id = c.send("tools/call", {"name": "game_stop", "arguments": {}})
                if interrupt == "game_stop" and progress and control_id is None and request_id not in replies:
                    control_id = c.send("tools/call", {"name": "game_stop", "arguments": {}})
                if request_id in replies:
                    if not final_trace:
                        final_trace = True
                        continue
                    if (len(trace["records"]) == 512 or (interrupt and control_id not in replies)
                            or (blocked_id is not None and blocked_id not in replies)):
                        continue
                    result = replies[request_id].get("result", {})
                    invalid = result.get("isError") is True
                    # Both checks run before the editor starts a game process.
                    endpoint = any(math.floor(e["t"] * physics_fps + 0.5) >= math.ceil(arguments.get("duration", 5) * physics_fps)
                                   for e in arguments.get("timeline", []))
                    bad_budget = not 1 <= arguments.get("log_limit_bytes", 1) <= 3145728
                    if (endpoint or bad_budget) and not observed and invalid:
                        return replies[request_id], replies.get(control_id)
                    playtest_require(len(observed) == 1, "game launch not observed")
                    pid, (args, process) = next(iter(observed.items()))
                    run_id = args[args.index("--rah-game") + 1]
                    data = None if invalid else playtest_reply(replies[request_id])
                    playtest_trace(data, records, pid, run_id, invalid)
                    if data is not None:
                        playtest_exit(data, process.exit_code(),
                                      0 if data.get("ended_by") in ("until", "duration") else None)
                        if interrupt in ("game_stop", "allow-list") or arguments.get("timeout", 30) < 5:
                            playtest_intervention(data, "stopped" if interrupt in ("game_stop", "allow-list") else "timeout", elapsed,
                                                  arguments.get("timeout", 30), progress_before_response)
                    return replies[request_id], replies.get(control_id)
        raise PlaytestFailure("response deadline exceeded")
    finally:
        for _, process in observed.values():
            process.close()


def mouse_plan() -> dict:
    """The fixture switches from 800x400 to 400x800 on the first release."""
    return {"scene": "res://mouse.tscn", "duration": 0.6, "probes": [{"path": ".:samples"}],
            "timeline": [{"t": t, "mouse_button": 1, "pressed": pressed,
                          "position_space": space, "position": pos}
                         for t, pressed, space, pos in (
                             (0.1, True, "normalized", [0.25, 0.75]),
                             (0.2, False, "viewport", [200, 300]),
                             (0.3, True, "viewport", [100, 600]),
                             (0.4, False, "normalized", [0.25, 0.75]))]}


MOUSE_SAMPLES = "+200,300 -200,300 +100,600 -100,600 "


def pointer_plan() -> dict:
    """Drag a slider, scroll both axes, drop a parcel and move two fingers independently."""
    def at(t, x, y, **event):
        return dict(t=t, position=[x / 800, y / 400], position_space="normalized", **event)

    return dict(scene="res://pointer.tscn", duration=1.4,
                probes=[{"path": path} for path in (".:hover", ".:motions", ".:wheel", ".:contacts", ".:dropped",
                                                    "Slider:value", "Panel:scroll_vertical", "Panel:scroll_horizontal")],
                timeline=[
                    at(0.1, 150, 100, mouse_motion=True),
                    at(0.2, 150, 100, mouse_button=1),
                    at(0.3, 450, 100, mouse_motion=True),
                    at(0.4, 450, 100, mouse_button=1, pressed=False),
                    at(0.5, 200, 250, mouse_motion=True),
                    at(0.55, 200, 250, scroll="up"),
                    at(0.6, 200, 250, scroll="down", factor=1.5),
                    at(0.65, 200, 250, scroll="left"),
                    at(0.7, 200, 250, scroll="right"),
                    at(0.75, 600, 200, mouse_motion=True),
                    at(0.8, 600, 200, mouse_button=1),
                    at(0.85, 700, 200, mouse_motion=True),
                    at(0.9, 700, 200, mouse_button=1, pressed=False),
                    at(1.0, 600, 100, touch=0),
                    at(1.0, 650, 300, touch=1),
                    at(1.1, 640, 80, touch_drag=0),
                    at(1.1, 630, 350, touch_drag=1),
                    at(1.2, 630, 350, touch=1, pressed=False),
                    at(1.2, 640, 80, touch=0, pressed=False),
                ])


def pointer_matches(row: dict) -> bool:
    if row["exit_code"] != 0 or row["errors"] or row["warnings"] or row["ended_by"] != "duration":
        return False
    values = row["probes"][-1]["values"]
    return (values[".:hover"] == "+-" and values["Slider:value"] > 80
            and values[".:motions"] == "0:0,0 1:300,0 0:-250,150 0:400,-50 1:100,0 "
            and values[".:dropped"] == "parcel:50,50"
            and values[".:wheel"] == "+4/10 -4/10 +5/15 -5/15 +6/10 -6/10 +7/10 -7/10 "
            and values["Panel:scroll_vertical"] > 0 and values["Panel:scroll_horizontal"] > 0
            and values[".:contacts"] == "+0 +1 0:40,-20 1:-20,50 -1 -0 ")


def playtest_audio(call, workspace: Path) -> None:
    """Measure the saved PCM independently, including silent and truncated controls."""
    import array
    import hashlib
    import wave

    checks = [{"from": 0, "to": 0.15, "expect": "silence"},
              {"from": 0.25, "to": 0.4, "expect": "sound"},
              {"from": 0.6, "to": 1, "expect": "silence"}]
    tone = {"t": 0.2, "call": "playtest_tone", "args": {}}
    data = playtest_reply(call("game_run", duration=1, fps=30, audio={"checks": checks},
                               scene="res://instances.tscn", probes=[{"path": ".:isolated"}],
                               instances=["quiet", "tone"], plans=[{"instance": "tone", "timeline": [tone]}]))
    quiet, player = data["instances"]
    for row in (quiet, player):
        playtest_require(playtest_rows(row)[-1]["values"][".:isolated"], "audio player storage overlapped")
        audio = row["audio"]
        path = Path(audio["path"])
        playtest_require(row["exit_code"] == 0 and not row["errors"] and not row["warnings"]
                         and path.parent == workspace.parent / "state" / "runs" / f"{row['run_id']}-{row['pid']}"
                         and hashlib.sha256(path.read_bytes()).hexdigest() == audio["sha256"], "audio artifact differs")
        with wave.open(str(path), "rb") as wav:
            rate = wav.getframerate()
            playtest_require(wav.getnchannels() == audio["channels"] == 2 and wav.getsampwidth() == 2
                             and wav.getnframes() == rate == audio["sample_rate"] == audio["sample_frames"],
                             "audio format or duration differs")
            samples = array.array("h", wav.readframes(rate))
        peak = max(map(abs, samples)) / 32768
        rms = math.sqrt(sum(s * s for s in samples) / len(samples)) / 32768
        playtest_require(math.isclose(peak, audio["peak"]) and math.isclose(rms, audio["rms"]),
                         "audio levels differ from PCM")
        if row is quiet:
            playtest_require(peak == 0 and audio["silent"] and not audio["passed"]
                             and audio["checks"][1]["status"] == "mismatch", "silence passed as sound")
        else:
            signal = samples[rate // 2:rate * 4 // 5:2]
            cycles = sum(a < 0 <= b for a, b in zip(signal, signal[1:]))
            playtest_require(64 <= cycles <= 68 and not audio["silent"] and audio["passed"]
                             and all(check["status"] == "passed" for check in audio["checks"]),
                             "tone pitch or cue timing differs")
    end = playtest_reply(call("game_run", scene="res://quit_scene.tscn", duration=1, audio={"checks": checks}))
    playtest_require(not end["audio"]["passed"] and end["audio"]["checks"][-1]["status"] == "incomplete",
                     "missing samples passed as silence")


def playtest_interactive(call, physics_fps: int) -> None:
    """Separate MCP requests must control the same bounded game process."""
    position = "Player:position:x"
    start = playtest_reply(call("game_run", interactive="start", duration=10, timeout=40,
                                probes=[{"path": position}, {"path": "GameState.frames"}, {"path": "Player:idle_ticks"}]))
    identity = start["run_id"], start["pid"]

    def control(op, **args):
        row = playtest_reply(call("game_run", interactive=op, run_id=identity[0], **args))
        playtest_require((row["run_id"], row["pid"]) == identity, "interactive process changed")
        return row

    def rejected(name, code, **args):
        reply = call(name, **args)
        playtest_require(protocol_error_code(reply.get("result", {})) == code, "interactive refusal differs")

    playtest_require(start["state"] == "paused" and start["frames"] == 0, "interactive start advanced")
    info = playtest_reply(call("host_info"))
    playtest_require(not info["upgrade_ready"] and info["game_instances"][0]["run_id"] == identity[0],
                     "session not visible or upgrade allowed")
    rejected("game_run", "bad_argument", interactive="step", run_id="stale")
    rejected("game_run", "busy", duration=1)
    rejected("project_switch", "busy", project="initial")
    rejected("game_run", "bad_argument", interactive="inspect", run_id=identity[0], paths=["Missing:visible"])
    for invalid in ({"frames": 601}, {"capture": True},
                    {"timeline": [{"t": 0, "action": "move_right"}, {"t": 0, "action": "missing"}]}):
        rejected("game_run", "bad_argument", interactive="step", run_id=identity[0], **invalid)
    still = control("inspect", paths=["GameState.frames"])
    playtest_require(still["values"] == {"GameState.frames": 0}, "invalid commands advanced the game")
    right = {"t": 0, "action": "move_right"}
    ticks = physics_fps // 10
    moved = control("step", frames=ticks, timeline=[right])
    playtest_require(moved["frames"] == ticks and abs(moved["values"][position] - 20) < 0.5, "step motion differs")
    time.sleep(0.15)
    playtest_require(control("inspect")["values"] == moved["values"], "paused game advanced")
    release = control("step", frames=ticks, timeline=[{"t": 0, "call": "playtest_state", "args": {}},
                                                  dict(right, t=0.05, pressed=False)])
    playtest_require(abs(release["values"][position] - 200 * (ticks + math.floor(0.05 * physics_fps + 0.5)) / physics_fps) < 0.5
                     and release["frames"] == 2 * ticks
                     and release["calls"][0]["result"] == {"frames": ticks, "pressed": True},
                     "held key, relative time or game call differs")
    resumed_at = time.monotonic()
    playtest_require(control("resume")["state"] == "running", "resume failed")
    time.sleep(0.25)
    paused = control("pause")
    elapsed = time.monotonic() - resumed_at
    playtest_require(paused["state"] == "paused" and 3 * ticks <= paused["frames"] <= 2 * ticks + elapsed * physics_fps + 3
                     and paused["values"]["Player:idle_ticks"] > moved["values"]["Player:idle_ticks"]
                     and control("inspect")["values"] == paused["values"], "resume or pause differs")
    stop = playtest_reply(call("game_stop"))
    done = control("inspect")
    playtest_require(stop["stopped"] and done["state"] == "finished" and done["ended_by"] == "stopped"
                     and done["frames"] == paused["frames"] and not done["errors"] and not done["warnings"],
                     "interactive stop or retained result differs")
    transient = "Player/Transient:visible"
    start = playtest_reply(call("game_run", interactive="start", duration=10,
                                probes=[{"path": transient}, {"path": "GameState.frames"}]))
    identity = start["run_id"], start["pid"]
    stepped = control("step", frames=6)
    playtest_require(stepped["frames"] == stepped["values"]["GameState.frames"] == 6
                     and stepped["missing_probes"] == [transient], "step lost its checkpoint")
    playtest_require(control("resume")["state"] == "running" and
                     playtest_reply(call("host_info"))["game_instances"][0]["state"] == "running"
                     and control("pause")["state"] == "paused", "missing probe concealed a control change")
    playtest_reply(call("game_stop"))
    playtest_require(control("inspect")["ended_by"] == "invalid", "missing final probe was ignored")
    start = playtest_reply(call("game_run", interactive="start", duration=0.1))
    identity = start["run_id"], start["pid"]
    end = control("step", frames=ticks)
    playtest_require(end["state"] == "finished" and end["ended_by"] == "duration" and end["frames"] == ticks,
                     "interactive duration differs")
    start = playtest_reply(call("game_run", interactive="start", duration=0.2))
    identity = start["run_id"], start["pid"]
    control("resume")
    time.sleep(0.5)
    end = control("inspect")
    playtest_require(end["ended_by"] == "duration" and end["frames"] == 2 * ticks,
                     "background completion missing")
    start = playtest_reply(call("game_run", interactive="start", timeout=5))
    identity = start["run_id"], start["pid"]
    time.sleep(5.5)
    end = control("inspect")
    playtest_require(end["ended_by"] == "timeout" and end["frames"] == 0,
                     "paused session escaped its deadline")


def playtest_player_plans(call, physics_fps: int) -> None:
    """Exercise name-based routing, inheritance, clearing and validation in real games."""
    names = ["right", "left", "observer", "silent"]
    right = [{"t": 0, "action": "move_right"}]
    left = [{"t": 0, "action": "move_left"}, {"t": 0.25, "action": "move_left", "pressed": False}]
    state = {"call": "playtest_state", "args": {}}
    position = "Player:position:x"
    args = dict(instances=names, duration=0.5, fps=100, timeout=30,
                timeline=right + [dict(state, t=0)], probes=[{"path": position, "every": 0.1}],
                plans=[{"instance": "silent", "probes": []},
                       {"instance": "observer", "timeline": [], "probes": [
                           {"path": position, "at": [0.25]}, {"path": "GameState.frames", "at": [0.25]}]},
                       {"instance": "left", "timeline": left + [dict(state, t=0.25)]}])
    halfway = math.floor(0.25 * physics_fps + 0.5)
    end = physics_fps // 2
    for options in ({"network": {"host": "left"}}, {}):
        data = playtest_reply(call("game_run", **args, **options))
        rows = data["instances"]
        playtest_require([r["instance"] for r in rows] == names and
                         all(r["ended_by"] == "duration" and r["frames"] == end and r["exit_code"] == 0
                             and not r["warnings"] and not r["errors"] for r in rows), "player run failed")
        if options:
            playtest_require(data["network"]["status"] == "ready", "player plans did not connect")
        for row, events in zip(rows[:2], (right, left)):
            playtest_motion(row, events, list(range(0, end + 1, physics_fps // 10)), physics_fps)
        playtest_motion(rows[2], [], [halfway, end], physics_fps)
        playtest_require([r["values"]["GameState.frames"] for r in playtest_rows(rows[2])] == [halfway, end]
                         and rows[3]["probes"] == [] and rows[2]["calls"] == [], "player arrays leaked")
        # Calls retain the requested time even when it lands between physics ticks.
        for row, frame, timestamp in ((rows[0], 0, 0), (rows[1], halfway, 0.25), (rows[3], 0, 0)):
            playtest_require(row["calls"] == [{"tool": "playtest_state", "frame": frame, "t": timestamp,
                                              "result": {"frames": frame, "pressed": frame == 0}}],
                             "player call routing differed")

    short = {"instance": "left", "duration": 0.25}
    split = dict(instances=names[:2], duration=0.5, plans=[short],
                 probes=[{"path": "GameState.frames", "at": [0.5]}])
    refused = call("game_run", **split)
    playtest_require(protocol_error_code(refused["result"]) == "bad_argument" and "plans[0]" in str(refused),
                     "short player accepted an inherited probe beyond its duration")
    short["probes"] = [{"path": "GameState.frames", "at": [0.25]}]
    rows = playtest_reply(call("game_run", **split))["instances"]
    playtest_require([row["frames"] for row in rows] == [end, math.ceil(0.25 * physics_fps)]
                     and all(row["ended_by"] == "duration" and row["exit_code"] == 0
                             and not row["errors"] and not row["warnings"]
                             and playtest_rows(row)[-1]["values"]["GameState.frames"] == row["frames"]
                             for row in rows), "offline replays did not stop on their own final frames")

    pair = dict(instances=names[:2], duration=0.25)
    refused = call("game_run", **pair, plans=[{"instance": "absent", "timeline": []}])
    playtest_require(protocol_error_code(refused["result"]) == "bad_argument" and "plans[0]" in str(refused),
                     "unknown plan member accepted")
    pair["plans"] = [{"instance": "right", "probes": [{"path": ".:missing"}]}]
    failed = playtest_reply(call("game_run", **pair, network={"host": "left"}))
    playtest_require(failed["network"]["reason"] == "invalid" and failed["network"]["instance"] == "right"
                     and all(r["frames"] == 0 for r in failed["instances"]), "invalid player released group")
    independent = playtest_reply(call("game_run", **pair))
    playtest_require([r["ended_by"] for r in independent["instances"]] == ["invalid", "duration"],
                     "invalid offline player affected sibling")


def playtest_replication(call, physics_fps: int) -> None:
    """A single client requests a point. The host publishes the result to idle peers."""
    check = {"path": ".:score", "expected": 1, "by": 0.8}
    network = {"host": "server", "checks": [check]}
    names = ["player", "observer", "server", "other"]
    args = dict(scene="res://instances.tscn", instances=names, duration=1, network=network,
                plans=[{"instance": "player", "timeline": [{"t": 0.15, "action": "move_right"}]}],
                probes=[{"path": ".:scorer"}, {"path": ".:requested"}, {"path": ".:score"}])

    def run(failed, **options):
        data = playtest_reply(call("game_run", **dict(args, **options)))
        playtest_require(data["network"]["replication"] == {"passed": not failed, "failed_instances": failed},
                         "replication verdict differed")
        return data["instances"]

    started = time.monotonic()
    plain = playtest_reply(call("game_run", **dict(args, network={"host": "server"})))
    playtest_require(time.monotonic() - started >= 0.95 and len(plain["instances"]) == 4 and
                     all(playtest_rows(row)[-1]["values"][".:score"] == 1 for row in plain["instances"]),
                     "network without checks skipped pacing or a remote score")
    for last in ("other", "divergent"):
        rows = run([] if last == "other" else [last], instances=names[:-1] + [last])
        actor = rows[0]["peer_id"]
        playtest_require(actor != 1 and rows[2]["peer_id"] == 1, "unexpected point authority")
        for row in rows:
            wrong = row["instance"] == "divergent"
            values = playtest_rows(row)[-1]["values"]
            result = row["replication"][0]
            playtest_require(row["ended_by"] == "duration" and not row["errors"] and not row["warnings"]
                             and values == {".:scorer": actor, ".:requested": row["instance"] == "player",
                                            ".:score": 2 if wrong else 1}, "score sender or delivery differed")
            playtest_require(result["initial"] == 0 and result["actual"] == values[".:score"]
                             and result["status"] == ("mismatch" if wrong else "passed")
                             and (result["settled_frame"] is None if wrong else
                                  0 < result["settled_frame"] <= result["by_frame"] == round(0.8 * physics_fps)),
                             "replication evidence differed")
    pair = ["player", "server"]
    rows = run(pair, instances=pair, plans=[{"instance": "player", "timeline": []}],
               network={"host": "server", "checks": [check, {"path": ".:requested", "expected": False}]})
    playtest_require(all([r["status"] for r in row["replication"]] == ["mismatch", "already_matched"]
                         for row in rows), "idle peers passed without a change")
    rows = run(pair, instances=pair, probes=[], network={"host": "server", "checks": [dict(check, by=0.05)]})
    playtest_require(all(not row["probes"] and row["replication"][0]["status"] == "late" for row in rows),
                     "late delivery passed or depended on probes")
    rows = run(pair, instances=pair, network={"host": "server", "checks": [dict(check, path=".:absent")]})
    playtest_require(all(row["frames"] == 0 for row in rows), "missing replication target released peers")
    rows = run(pair, instances=pair, timeout=0.001)
    playtest_require(all(row["frames"] == 0 for row in rows), "incomplete session passed replication")


def playtest_outage_sample(samples: list[dict], left: int, joined: int, deadline: int) -> dict:
    """Use the last scheduled observation strictly inside this peer's outage, by the score deadline."""
    frame = min(deadline, joined - 1)
    for sample in samples:
        if frame > left and sample["frame"] == frame:
            return sample["values"]
    raise PlaytestFailure("missing in-outage score observation")


def playtest_recovery(call, physics_fps: int) -> None:
    """A client misses a score, rejoins under a new ID and needs a host snapshot."""
    cycle = {"instance": "observer", "disconnect": 0.15, "reconnect": 0.7, "by": 1.1}
    # Each process starts its own clock. A peer can already have seen the
    # reconnect at 0.6 s. Keep that deadline and sample from the scoring input.
    score_frame, deadline = round(0.4 * physics_fps), round(0.6 * physics_fps)
    times = [f / physics_fps for f in range(score_frame, deadline + 1)] + [1.2]
    frames = [round(t * physics_fps) for t in (*times, 1.3)]
    for host in ("server", "no_sync"):
        names = ["observer", host, "player", "idle"]
        group = {"host": host, "reconnects": [cycle], "checks": [{"path": ".:score", "expected": 1}]}
        data = playtest_reply(call("game_run", scene="res://instances.tscn", instances=names, network=group,
                                   duration=1.3, plans=[{"instance": "player", "timeline": [
                                       {"t": 0.4, "action": "move_right"}]}],
                                   probes=[{"path": ".:" + key, "at": times} for key in
                                           ("own_id", "score", "peer_count", "departures", "losses", "scorer")]))
        rows = data["instances"]
        recovery = data["network"]["recovery"]
        event = recovery["events"][0]
        playtest_require(recovery["passed"] and event["status"] == "passed" and
                         event["old_peer_id"] == rows[0]["peer_id"] and event["new_peer_id"] > 1 and
                         event["new_peer_id"] not in {r["peer_id"] for r in rows} and
                         all(event["left_frames"][n] < event["joined_frames"][n] <= round(1.1 * physics_fps) for n in names),
                         "client roster did not recover")
        restored = host == "server"
        playtest_require(data["network"]["replication"] == {
            "passed": restored, "failed_instances": [] if restored else ["observer"]},
            "rejoin confused with state restoration")
        for row in rows:
            name = row["instance"]
            returning = name == "observer"
            samples = playtest_rows(row)
            away = playtest_outage_sample(samples, event["left_frames"][name], event["joined_frames"][name], deadline)
            # Inspect the restored roster before normal shutdown can remove a faster peer.
            end = samples[-2]["values"]
            playtest_require([r["frame"] for r in samples] == frames and not row["errors"] and not row["warnings"]
                             and away[".:score"] == (0 if returning else 1)
                             and away[".:scorer"] == (0 if returning else rows[2]["peer_id"])
                             and away[".:peer_count"] == (0 if returning else 2)
                             and away[".:own_id"] == (0 if returning else row["peer_id"])
                             and end[".:own_id"] == (event["new_peer_id"] if returning else row["peer_id"])
                             and end[".:peer_count"] == 3 and end[".:losses"] == int(returning)
                             and end[".:departures"] == int(name == host)
                             and end[".:score"] == (1 if restored or not returning else 0)
                             and end[".:scorer"] == (rows[2]["peer_id"] if restored or not returning else 0),
                             "game observations during or after outage differed")

    pair = dict(scene="res://instances.tscn", instances=["server", "observer"], duration=2.3)
    second = dict(cycle, disconnect=cycle["by"] + 1 / physics_fps, reconnect=1.7, by=2.1)
    repeat = playtest_reply(call("game_run", **pair, network={"host": "server", "reconnects": [cycle, second]}))
    result = repeat["network"]["recovery"]
    first, last = result["events"]
    playtest_require(result["passed"] and first["new_peer_id"] == last["old_peer_id"]
                     and len({first["old_peer_id"], last["old_peer_id"], last["new_peer_id"]}) == 3,
                     "second reconnect lost player identity")
    for frame, status in [(1, "not_disconnected"), (physics_fps // 3, "not_reconnected")]:
        missed = playtest_reply(call("game_run", **pair, network={"host": "server", "reconnects": [cycle]},
                                     until={"path": "GameState.frames", "op": ">=", "value": frame}))
        result = missed["network"]["recovery"]
        playtest_require(not result["passed"] and result["events"][0]["status"] == status,
                         "early end reported the wrong recovery outcome")


def playtest_instances(c: MCPClient, baseline: set[int], workspace: Path, physics_fps: int) -> None:
    """Prove concurrent processes, independent storage and selective shutdown."""
    names = ["host", "first", "second", "third"]
    args = {"scene": "res://instances.tscn", "instances": names, "duration": 600, "timeout": 30,
            "probes": [{"path": ".:label"}, {"path": ".:isolated"}], "log_limit_bytes": 8192}

    def call(name, **arguments):
        return c.request("tools/call", {"name": name, "arguments": arguments}, timeout=45)

    def finished(reply, labels, outcomes):
        playtest_require(playtest_job_pids(c) == baseline, "instance process survived group")
        rows = playtest_reply(reply).get("instances", [])
        playtest_require([r["instance"] for r in rows] == labels
                         and len({r["pid"] for r in rows}) == len(labels)
                         and len({r["run_id"] for r in rows}) == len(labels), "group identities differ")
        playtest_require([r["ended_by"] for r in rows] == outcomes, "group outcomes differ")
        playtest_require(not any(workspace.parent.glob("state/players-*/game-*")), "instance files retained")
        for row in rows:
            playtest_require(not row["warnings"] and not row["errors"], "unexpected instance diagnostics")
            if row["ended_by"] == "timeout":
                continue
            if row["ended_by"] == "invalid":
                playtest_require(row["error"]["details"]["code"] == "bad_argument", "missing member error")
                continue
            values = playtest_rows(row)[-1]["values"]
            playtest_require(values == {".:label": row["instance"], ".:isolated": True},
                             "instance storage or probe isolation failed")
            # The debugger can coalesce multiple prints in one output event.
            markers = [line for chunk in row["log"] for line in chunk.splitlines() if line.startswith("MEMBER_")]
            playtest_require(markers == ["MEMBER_" + row["instance"]], "instance log routing failed")
        return rows

    duplicate = call("game_run", instances=["host", "host"])
    playtest_require(protocol_error_code(duplicate["result"]) == "bad_argument"
                     and playtest_job_pids(c) == baseline, "duplicate instance not rejected")
    pending = c.send("tools/call", {"name": "game_run", "arguments": args})
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        live = playtest_reply(call("host_info")).get("game_instances", [])
        if len(live) == 4 and all(r["state"] == "running" and r["frames"] > 0 for r in live):
            break
        time.sleep(0.05)
    else:
        raise PlaytestFailure("four instances did not run concurrently")
    pids = {r["instance"]: r["pid"] for r in live}
    playtest_require(list(pids) == names and playtest_job_pids(c) == baseline | set(pids.values()),
                     "reported instance processes differ")
    refused = call("game_stop", instance="absent")
    playtest_require(protocol_error_code(refused["result"]) == "bad_argument", "unknown stop accepted")
    stop = playtest_reply(call("game_stop", instance="first"))
    playtest_require(stop["instances"] == ["first"] and stop["run_id"] == live[1]["run_id"]
                     and playtest_job_pids(c) == baseline | (set(pids.values()) - {pids["first"]}),
                     "targeted stop changed other processes")
    stop_id = c.send("tools/call", {"name": "game_stop", "arguments": {}})
    replies = {}
    for _ in range(2):
        reply = c.wait_for(lambda m: m.get("id") in (stop_id, pending), 20)
        playtest_require(reply is not None, "group stop timed out")
        replies[reply["id"]] = reply
    playtest_require(playtest_reply(replies[stop_id])["instances"] == ["host", "second", "third"],
                     "group stop missed a member")
    finished(replies[pending], names, ["stopped"] * 4)
    invalid = call("game_run", instances=names[:2], probes=[{"path": ".:unknown_property"}])
    finished(invalid, names[:2], ["invalid"] * 2)
    pair = ["early_exit", "host"]
    rows = finished(call("game_run", **dict(args, instances=pair, duration=0.5)), pair, ["exited", "duration"])
    playtest_require([r["exit_code"] for r in rows] == [7, 0], "independent exit codes differ")
    # Also check the ordinary debugger log path, without a private log file.
    del args["log_limit_bytes"]
    finished(call("game_run", **dict(args, instances=names[:2], duration=0.5)), names[:2], ["duration"] * 2)
    finished(call("game_run", **dict(args, instances=names[:2], timeout=1)), names[:2], ["timeout"] * 2)
    # Compare debugger membership with independent game-side observations at frame zero.
    setup = dict(args, duration=0.5, network={"host": "second"},
                 probes=[{"path": ".:" + key, "at": [0]} for key in ("own_id", "peer_count", "server_on_entry")])
    data = playtest_reply(call("game_run", **setup))
    group = data["network"]
    rows = data["instances"]
    ids = {row["peer_id"] for row in rows}
    playtest_require(group["status"] == "ready" and group["host"] == "second" and 0 < group["port"] <= 65535
                     and len(ids) == 4 and [r["instance"] for r in rows] == names, "network startup differed")
    for row in rows:
        host = row["instance"] == "second"
        first = playtest_rows(row)[0]
        playtest_require(row["ended_by"] == "duration" and not row["errors"] and not row["warnings"]
                         and row["role"] == ("host" if host else "client") and (row["peer_id"] == 1) == host
                         and row["peers"] == sorted(ids - {row["peer_id"]}) and first["frame"] == 0
                         and first["values"] == {".:own_id": row["peer_id"], ".:peer_count": 3,
                                                 ".:server_on_entry": host}, "game membership differed")
    pair = dict(setup, instances=["guest", "second"])
    for reason, options in [
        ("timeout", {"network": {"host": "second", "timeout": 0.001}}),
        ("peer_replaced", {"instances": ["replace_peer", "second"]}),
        ("invalid", {"probes": [{"path": ".:missing"}]}),
    ]:
        data = playtest_reply(call("game_run", **dict(pair, **options)))
        playtest_require(data["network"]["status"] == "failed" and data["network"]["reason"] == reason
                         and all(r["frames"] == 0 for r in data["instances"])
                         and playtest_job_pids(c) == baseline and not any(workspace.parent.glob("state/players-*/game-*")),
                         "network failure or cleanup differed: " + reason)
    slow = dict(pair, instances=["guest", "slow_host"], network={"host": "slow_host"})
    pending = c.send("tools/call", {"name": "game_run", "arguments": slow})
    live = playtest_reply(call("host_info"))["game_instances"]
    playtest_require(live[0]["state"] == "waiting" and live[0]["pid"] is None and live[1]["role"] == "host",
                     "client started before host listened")
    stop = playtest_reply(call("game_stop", instance="guest"))
    data = playtest_reply(c.wait_for(lambda m: m.get("id") == pending, 20))
    playtest_require(stop["instances"] == ["slow_host"] and data["network"]["reason"] == "stopped"
                     and [r["ended_by"] for r in data["instances"]] == ["not_started", "stopped"]
                     and playtest_job_pids(c) == baseline and not any(workspace.parent.glob("state/players-*/game-*")),
                     "startup cancellation left a peer or private files")
    finished(call("game_run", **dict(args, instances=names[:2], duration=0.5)), names[:2], ["duration"] * 2)
    mouse = mouse_plan()
    raw = [{"t": 0.1, "mouse_button": 1, "position": [32, 32]},
           {"t": 0.2, "mouse_button": 1, "position": [32, 32], "position_space": "window", "pressed": False}]
    result = playtest_reply(call("game_run", **mouse, instances=["mapped", "raw"],
                                 plans=[{"instance": "raw", "timeline": raw}]))
    rows = result["instances"]
    playtest_require(all(r["exit_code"] == 0 and not r["errors"] and not r["warnings"] for r in rows),
                     "mouse run failed")
    playtest_require([r["probes"][-1]["values"][".:samples"] for r in rows] ==
                     [MOUSE_SAMPLES, "+400,200 -400,200 "], "mouse coordinates differ")
    pointer = pointer_plan()
    result = playtest_reply(call("game_run", **pointer, instances=["shared", "custom"],
                                 plans=[{"instance": "custom", "timeline": pointer["timeline"]}]))
    playtest_require(len(result["instances"]) == 2 and all(map(pointer_matches, result["instances"])),
                     "pointer events or control responses differ")
    playtest_audio(call, workspace)
    playtest_interactive(call, physics_fps)
    playtest_player_plans(call, physics_fps)
    playtest_replication(call, physics_fps)
    playtest_recovery(call, physics_fps)
    playtest_require(playtest_job_pids(c) == baseline and not any(workspace.parent.glob("state/players-*/game-*")),
                     "group left processes or files")
    playtest_require("game_instances" not in playtest_reply(call("host_info")), "stale instance state")


def playtest_persistent(tmp: Path, options: Namespace, physics_fps: int) -> None:
    # The regular playtest project has an autoload, which requires fresh processes.
    project = fresh_fixture(tmp, "persistent-project")
    with (project / "project.godot").open("a") as settings:
        settings.write(f"\n[physics]\ncommon/physics_ticks_per_second={physics_fps}\n"
                       '\n[input]\nmove_right={"deadzone": 0.2, "events": []}\n')
    (project / "main.gd").write_text("""extends Node2D

var player_pid: int = OS.get_process_id()
var held_ticks: int = 0

func _physics_process(_delta: float) -> void:
    if Input.is_action_pressed(&"move_right"):
        held_ticks += 1
""")
    initial = protocol_snapshot(project)
    probes = [{"path": ".:held_ticks", "every": 0.1}, {"path": ".:player_pid"}]
    held = {"duration": 0.2, "fps": physics_fps, "timeline": [{"t": 0, "action": "move_right"}], "probes": probes}
    plans = [held, dict(held, duration=0.3, timeline=[]), held]
    args = Namespace(**vars(options))
    args.project, args.jobs, args.persistent = project, 1, False
    fresh = rah_run.execute(args, plans)
    args.persistent = True
    batch = rah_run.execute(args, plans)
    playtest_require(not any(args.work_root.iterdir()) and protocol_snapshot(project) == initial,
                     "persistent player left files")
    playtest_require(len(fresh) == len(batch) == len(plans), "persistent result count differs")
    pids = set()
    for i, (plan, expected, actual) in enumerate(zip(plans, fresh, batch)):
        playtest_require("batch_index" not in expected and "batch_size" not in expected,
                         "fresh run unexpectedly batched")
        frames = round(plan["duration"] * physics_fps)
        for result in (expected, actual):
            playtest_require(result.get("ok") and result.get("fps") == result.get("physics_fps") == physics_fps,
                             "persistent or fresh player failed")
            playtest_terminal(result, frames, "duration", physics_fps=physics_fps)
            result.pop("timing_ns", None)
            # Check the process identity separately from deterministic scene state.
            pid = result["probes"][-1]["values"].pop(".:player_pid", None)
            playtest_require(type(pid) is int and pid > 0, "player identity missing")
            if result is actual:
                pids.add(pid)
        playtest_require(actual == dict(expected, batch_index=i, batch_size=len(plans)),
                         "persistent replay differs from fresh run")
        playtest_require([(r["frame"], r["values"].get(".:held_ticks")) for r in actual["probes"]]
                         == [(f, f if plan["timeline"] else 0) for f in range(0, frames + 1, physics_fps // 10)],
                         "persistent scene or input state differs")
    playtest_require(len(pids) == 1, "persistent replay used multiple players")

    # The command ran, the game disagreed, or the command itself was invalid.
    # Keep those outcomes distinct, even with a repeating probe on the same path.
    rule = {"at": 0.05, "path": ".:held_ticks", "op": "gt", "value": 0}
    command = dict(held, expect=[rule])
    commands = tmp / "commands.json"
    commands.write_text(json.dumps([command, dict(command, timeline=[]),
                                     dict(command, timeline=[{"t": 0, "action": "unknown_action"}])]))
    check_args = Namespace(**vars(args))
    check_args.plans, check_args.reference, check_args.retest = commands, None, None
    check_args.verify = True
    check_args.adaptive, check_args.plans_only, check_args.case, check_args.tolerance = False, False, None, 1e-5
    report = rah_check.check(check_args)
    statuses = [case["expectation_results"][0]["status"] for case in report["cases"]]
    playtest_require(not report["ok"] and report["error_cases"] == 2
                     and statuses == ["pass", "mismatch", "invalid_run"]
                     and report["verification"] == {"verified": 1, "mismatch": 1, "inconclusive": 1, "unchecked": 0},
                     "command errors and gameplay mismatches differ")
    mismatch, = [g for g in report["groups"] if g["cases"] == ["plan-1"]]
    playtest_require(any(site["script"] == "res://main.gd" and site["function"] == "_physics_process"
                         for site in mismatch["sites"]), "missing held_ticks writer")
    saved = tmp / "check.json"
    saved.write_text(json.dumps(report), encoding="utf8")
    check_args.plans, check_args.retest, check_args.group = None, saved, [mismatch["id"]]
    focused = rah_check.check(check_args)
    playtest_require(not focused["ok"] and focused["case_count"] == focused["verification"]["mismatch"] == 1
                     and focused["not_rerun"] == ["plan-0", "plan-2"], "group did not isolate the failing case")
    playtest_require(not any(args.work_root.iterdir()) and protocol_snapshot(project) == initial,
                     "expectation check left files")

    # Double the count on the disposable project. The loose rule still passes,
    # but its observed value must change when the repair reruns it.
    ticks = physics_fps // 10
    check_args.plans = tmp / "repair-plans.json"
    check_args.retest = check_args.group = None
    check_args.plans.write_text(json.dumps([
        dict(held, expect=[dict(rule, at=0.1)]),
        dict(held, expect=[dict(rule, at=0.2, op="eq", value=2 * ticks)]),
    ]), encoding="utf8")
    source = project / "main.gd"
    original = source.read_bytes()
    try:
        source.write_bytes(original.replace(b"held_ticks += 1", b"held_ticks += 2"))
        before = rah_check.check(check_args)
    finally:
        source.write_bytes(original)
    observed = [case["expectation_results"][0]["actual"] for case in before["cases"]]
    playtest_require(not before["ok"] and before["diagnosis"]["group_count"] == 1
                     and [case["verification"] for case in before["cases"]] == ["verified", "mismatch"]
                     and observed == [2 * ticks, 4 * ticks],
                     "doubled tick count did not reproduce the mismatch")
    check_args.repair = tmp / "before.json"
    check_args.repair.write_text(json.dumps(before), encoding="utf8")
    check_args.plans = check_args.retest = check_args.group = None
    after = rah_check.check(check_args)
    playtest_require(after["ok"] and after["repair"]["verified"] and after["repair"]["fixed"] == ["plan-1"]
                     and after["diagnosis"]["group_count"] == 0 and after["focused_cases"] == ["plan-1"]
                     and after["not_rerun"] == [] and after["verification"]["verified"] == 2
                     and [case["name"] for case in after["cases"]] == ["plan-1", "plan-0"]
                     and [case["expectation_results"] for case in after["cases"]] == [
                         [{"frame": n, "status": "pass", "actual": n}] for n in (2 * ticks, ticks)],
                     "repair did not verify the mismatch and rerun the passing command")
    evidence = after["repair"]["evidence"]
    playtest_require(len(evidence) == 1 and evidence[0]["case"] == "plan-1"
                     and evidence[0]["before"] == before["cases"][1]["expectation_results"][0]
                     and evidence[0]["after"] == after["cases"][0]["expectation_results"][0],
                     "repair evidence differs from the original and rerun observations")
    playtest_require(not any(args.work_root.iterdir()) and protocol_snapshot(project) == initial,
                     "repair check left files")

    # Reloading this scene in the same process can produce 1, 2, 3 instead of 1, 1, 1.
    with (project / "main.gd").open("a") as script:
        script.write("""
static var starts: int = 0
var seen: int = 0

func _ready() -> void:
    starts += 1
    seen = starts
""")
    initial = protocol_snapshot(project)
    counter = {"duration": 0.2, "fps": physics_fps, "probes": [{"path": ".:seen"}]}
    isolated = rah_run.execute(args, [counter] * 3)
    playtest_require(len(isolated) == 3 and all(
        row.get("ok") and "batch_index" not in row and row.get("probes")
        and row["probes"][-1]["values"].get(".:seen") == 1 for row in isolated
    ), "persistent replay leaked static state")
    playtest_require(not any(args.work_root.iterdir()) and protocol_snapshot(project) == initial,
                     "persistent fallback left files")


def playtest_suite(cfg: rah_build.Config, tmp: Path, physics_fps: int = 60) -> list[str]:
    """M4 data playtesting. Only fixed labels reach the report."""
    problems, c = [], None
    scenario = "setup"
    workspace = project = None
    initial = fixture = None

    def check(ok, label):
        if not ok:
            problems.append(scenario + ": " + label)

    try:
        project = fresh_fixture(tmp, "playtest-project", "playtest")
        # Bound trace production in this disposable copy; fixed-step delta is unchanged.
        script = project / "scripts/game_state.gd"
        script.write_text(script.read_text().replace("frames += 1", "OS.delay_usec(2000)\n\tframes += 1"))
        if physics_fps != 60:
            settings = project / "project.godot"
            settings.write_text(settings.read_text() + "\n[physics]\ncommon/physics_ticks_per_second=30\n")
        fixture = protocol_snapshot(project)
        c = start_client(cfg, project, tmp / "playtest-data", "gate-playtest")
        initialize(c)
        listing = c.request("tools/list", timeout=900)
        descriptors = {t["name"]: t for t in listing.get("result", {}).get("tools", [])}
        if not {"game_run", "game_stop", "host_info", "debug_mark", "debug_read"} <= descriptors.keys():
            problems.append("setup: missing playtest tools")
            return problems
        annotations = descriptors["game_run"].get("annotations", {})
        check(annotations.get("readOnlyHint") is True and annotations.get("openWorldHint") is False
              and annotations.get("idempotentHint", False) is False, "run annotations differ")
        info = playtest_reply(c.request("tools/call", {"name": "host_info", "arguments": {}}, timeout=900))
        value = info.get("project", {}).get("path")
        if info.get("ready") is not True or not isinstance(value, str) or canonical(value) == canonical(project):
            raise PlaytestFailure("playtest workspace unavailable")
        workspace = Path(value)
        initial = protocol_snapshot(workspace)
        check(all(initial.get(p) == digest for p, digest in fixture.items()), "import changed fixture")
        check(all(p.endswith((".uid", ".import")) for p in initial.keys() - fixture.keys()),
              "import added unexpected files")
        baseline = playtest_job_pids(c)
        if info.get("pid") not in baseline or c.proc.pid not in baseline or len(baseline) != 2:
            raise PlaytestFailure("playtest process baseline differs")

        scenario = f"group at {physics_fps} Hz"
        playtest_instances(c, baseline, workspace, physics_fps)
        check(protocol_snapshot(workspace) == initial, "group changed workspace")
        check(protocol_snapshot(project) == fixture, "group changed source")
        seen_runs = set()

        def verify(function, *args):
            try:
                function(*args)
            except PlaytestFailure as error:
                check(False, str(error))

        def run(arguments, interrupt=None, refusal=None):
            try:
                reply, control = playtest_exchange(c, baseline, arguments, interrupt, physics_fps)
                check(not protocol_has_path(reply), "run result contains an absolute path")
                if refusal:
                    result = reply.get("result", {})
                    check("error" not in reply and result.get("isError") is True
                          and protocol_error_code(result) == refusal, "refusal code differs")
                    return protocol_error_details(result), result
                data = playtest_reply(reply)
                check(isinstance(data.get("run_id"), str) and data["run_id"] not in seen_runs,
                      "run identity reused")
                seen_runs.add(data.get("run_id"))
                check(data.get("fps") == arguments.get("fps", physics_fps), "fps differs")
                check(data.get("physics_fps") == physics_fps, "physics fps differs")
                if data.get("ended_by") in ("duration", "until"):
                    check(data.get("exit_code") == 0, "normal exit code differs")
                check(isinstance(data.get("warnings"), list) and not data["warnings"], "unexpected warnings")
                if scenario != "error":
                    check(data.get("errors") == [], "unexpected errors")
                return data, control
            finally:
                check(protocol_snapshot(workspace) == initial, "workspace changed")
                check(protocol_snapshot(project) == fixture, "source fixture changed")

        def game_calls():
            nonlocal scenario
            scenario = str(physics_fps) + "Hz-game-calls"
            events = [{"t": 0, "action": "move_right"},
                      {"t": 0, "call": "playtest_state", "args": {}},
                      {"t": 0.1, "action": "move_right", "pressed": False},
                      {"t": 0.1, "call": "playtest_state", "args": {}}]
            plan = {"duration": 0.25, "fps": 100, "timeline": events,
                    "probes": [{"path": "GameState.frames"}]}
            data, _ = run(plan)
            check("playtest_state" in data.get("game_tools", []), "game tool listing missing")
            check(data.get("calls") == [
                {"t": t, "frame": round(t * physics_fps), "tool": "playtest_state",
                 "result": {"frames": round(t * physics_fps), "pressed": pressed}}
                for t, pressed in ((0, True), (0.1, False))], "game call order/frame/results differ")
            verify(playtest_terminal, data, math.ceil(0.25 * physics_fps), "duration",
                   ("GameState.frames",), physics_fps)
            scenario = str(physics_fps) + "Hz-offline"
            work = tmp / "offline"
            work.mkdir()
            bad = {"timeline": [{"t": t, "action": "move_right"} for t in (0.2, 0.1, 0.15)]}
            # An invalid schedule is rejected before a game process launches.
            reply = c.request("tools/call", {"name": "game_run", "arguments": bad}, timeout=30)
            error = reply.get("result", {})
            check(error.get("isError") and protocol_error_code(error) == "bad_argument",
                  "unordered timeline accepted")
            details = protocol_error_details(error)
            check(details.get("reason") == "unordered" and details.get("previous_t") == 0.2
                  and details.get("unordered_indices") == [1, 2] and details.get("guidance"),
                  "missing timeline repair details")
            options = Namespace(project=project, work_root=work, jobs=2, timeout=20,
                                redot=cfg.work / "rah" / rah_build.EDITOR_EXE)
            inspect = dict(plan, discover=True)
            # Offline preflight rejects the whole batch before starting any players.
            try:
                rah_run.execute(options, [inspect, bad, inspect])
            except rah_run.TimelineError as exc:
                refused = rah_run.bad_argument(exc)
                check(exc.details.get("plan") == 1 and exc.details.get("unordered_indices") == [1, 2],
                      "offline refusal did not identify the invalid plan and events")
            else:
                raise PlaytestFailure("offline batch accepted an unordered timeline")
            check(not any(work.iterdir()) and protocol_snapshot(project) == fixture,
                  "offline refusal left files")
            first, repeat = rah_run.execute(options, [inspect, inspect])
            catalog = first.get("catalog", {})
            check(catalog == repeat.get("catalog") and {"move_left", "move_right"} <= set(catalog.get("actions", []))
                  and {"Player:speed", "Player:position:x"} <= set(catalog.get("paths", []))
                  and catalog.get("scripts", {}).get("Player") == "res://scripts/player.gd",
                  "offline discovery missed inputs or player state")
            for result in (first, repeat):
                check(result["ok"] and all(result.get(k) == data.get(k) for k in
                      ("frames", "ended_by", "physics_fps", "calls", "errors", "warnings")),
                      "offline player differs from editor run")
                # MCP rounds non-terminating timestamps at 30 Hz.
                rows = result.get("probes", [])
                check(len(rows) == len(data["probes"]) and all(
                    math.isclose(row["t"], expected["t"], rel_tol=1e-13)
                    and dict(row, t=expected["t"]) == expected
                    for row, expected in zip(rows, data["probes"])), "offline probe differs")
            check(not refused["ok"] and refused.get("error", {}).get("details", {}).get("reason") == "unordered",
                  "offline refusal lost diagnostics")
            check(not any(work.iterdir()) and protocol_snapshot(project) == fixture,
                  "offline player left files")
            scenario = str(physics_fps) + "Hz-persistent"
            playtest_persistent(tmp, options, physics_fps)
            scenario = str(physics_fps) + "Hz-unknown-game-tool"
            _, result = run({"duration": 0.25, "timeline": [events[1],
                {"t": 0.1, "call": "missing_game_tool", "args": {}}]}, refusal="bad_argument")
            check("missing_game_tool" in json.dumps(result), "unknown game tool refusal unnamed")

        if physics_fps == 30:
            first = {}
            for repeat in (False, True):
                for outcome, action in (("win", "move_right"), ("loss", "move_left")):
                    scenario = "30Hz-" + ("repeat-" if repeat else "") + outcome
                    events = [{"t": 0, "action": action}]
                    data, _ = run({"duration": 5.01, "fps": 100, "timeline": events,
                        "until": {"path": "GameState.result", "op": "!=", "value": ""},
                        "probes": [{"path": "Player:position:x", "every": 0.1},
                                   {"path": "GameState.result", "every": 1 / 30},
                                   {"path": "GameState.frames", "every": 1 / 30}]})
                    frame = data["frames"]
                    check(data.get("until_value") == outcome, "outcome differs")
                    verify(playtest_motion, data, events, list(range(0, frame, 3)) + [frame], 30)
                    verify(playtest_transition, data, outcome, 30)
                    verify(playtest_terminal, data, frame, "until", ("GameState.frames",), 30)
                    rows = playtest_rows(data)
                    check(all(abs(r["t"] - r["frame"] / 30) < 1e-6 for r in rows), "probe times differ")
                    if repeat:
                        check(json.dumps(rows, sort_keys=True, allow_nan=False)
                              == json.dumps(first[outcome], sort_keys=True, allow_nan=False), "probe rows differ")
                    else:
                        first[outcome] = rows
            scenario = "30Hz-exact-until"
            data, _ = run({"duration": 1.01,
                "until": {"path": "GameState.frames", "op": ">=", "value": 17},
                "probes": [{"path": "GameState.frames", "every": 1 / 30}]})
            verify(playtest_terminal, data, 17, "until", ("GameState.frames",), 30)
            check(data.get("until_value") == 17, "until value differs")
            game_calls()
            return problems

        first = {}
        for repeat in (False, True):
            for outcome, action in (("win", "move_right"), ("loss", "move_left")):
                scenario = ("repeat-" if repeat else "") + outcome
                data, _ = run({"duration": 5, "timeline": [{"t": 0, "action": action}],
                    "until": {"path": "GameState.result", "op": "!=", "value": ""},
                    "probes": [{"path": "Player:position:x", "every": 0.25},
                               {"path": "GameState.result", "every": 0.017}]})
                check(data.get("ended_by") == "until" and data.get("until_value") == outcome,
                      "outcome differs")
                rows = playtest_rows(data)
                check(rows[-1]["values"].get("GameState.result") == outcome, "terminal result missing")
                positions = [r for r in rows if "Player:position:x" in r["values"]]
                frames = data.get("frames")
                if type(frames) is not int or not 0 < frames <= 300:
                    raise PlaytestFailure("playtest frame count invalid")
                check([r["frame"] for r in positions] == list(range(0, frames, 15)) + [frames],
                      "position sample cadence differs")
                verify(playtest_motion, data, [{"t": 0, "action": action}], list(range(0, frames, 15)) + [frames])
                verify(playtest_transition, data, outcome)
                check(all(abs(r["t"] - r["frame"] / 60) < 1e-6 for r in rows), "probe times differ")
                check(rows[-1]["frame"] == frames, "terminal frame differs")
                if repeat:
                    check(json.dumps(rows, sort_keys=True, allow_nan=False)
                          == json.dumps(first[outcome], sort_keys=True, allow_nan=False), "probe rows differ")
                else:
                    first[outcome] = rows

        scenario = "exact-until"
        data, _ = run({"duration": 1, "until": {"path": "GameState.frames", "op": ">=", "value": 17},
                       "probes": [{"path": "GameState.frames", "every": 0.017}]})
        verify(playtest_terminal, data, 17, "until", ("GameState.frames",))
        check(data.get("until_value") == 17, "until value differs")
        for label, events, duration, frames in (
            ("duration", [], 5, [0, 150, 300]),
            ("held", [{"t": 0, "action": "move_right"}], 1, [0, 30, 60]),
            ("timeline", [{"t": 0.25, "action": "move_right"},
                          {"t": 0.5, "action": "move_right", "pressed": False},
                          {"t": 0.75, "action": "move_left"},
                          {"t": 1, "action": "move_left", "pressed": False}],
             1.25, [0, 15, 30, 45, 60, 75])):
            scenario = label
            args = {"duration": duration, "probes": [
                {"path": "Player:position:x", "at": [f / 60 for f in frames]},
                {"path": "GameState.frames"}, {"path": "GameState.result"}]}
            if events:
                args["timeline"] = events
            data, _ = run(args)
            verify(playtest_terminal, data, frames[-1], "duration", ("GameState.frames",))
            verify(playtest_motion, data, events, frames)
            check(playtest_rows(data)[-1]["values"].get("GameState.result") == "", "idle result differs")
        scenario = "endpoint"
        _, result = run({"duration": 1.01, "timeline": [{"t": 1.009, "action": "move_right"}]},
                        refusal="bad_argument")
        check("timeline" in json.dumps(result), "endpoint refusal unnamed")
        scenario = "last-valid-frame"
        events = [{"t": 1, "action": "move_right"}]
        data, _ = run({"duration": 1.01, "timeline": events,
                       "probes": [{"path": "Player:position:x", "at": [0, 1, 1.01]},
                                  {"path": "GameState.frames"}]})
        verify(playtest_terminal, data, 61, "duration", ("GameState.frames",))
        verify(playtest_motion, data, events, [0, 60, 61])
        scenario = "error"
        data, _ = run({"scene": "res://error_scene.tscn", "duration": 1,
                       "probes": [{"path": "GameState.frames"}, {"path": ".:_count"}]})
        verify(playtest_terminal, data, 60, "duration", ("GameState.frames", ".:_count"))
        errors = data.get("errors", [])
        check(data.get("ended_by") == "duration", "runtime error stalled run")
        check(isinstance(errors, list) and len(errors) == 1 and isinstance(errors[0], dict)
              and errors[0].get("file") == "res://scripts/error_on_frame.gd"
              and errors[0].get("line") == 13, "runtime error location or count differs")
        if isinstance(errors, list) and len(errors) == 1 and isinstance(errors[0], dict):
            error = errors[0]
            stack = error.get("stack")
            check(error.get("frame") == 10 and bool(error.get("message")),
                  "runtime error frame or message missing")
            check(isinstance(stack, list) and bool(stack) and isinstance(stack[0], dict)
                  and stack[0].get("file") == "res://scripts/error_on_frame.gd"
                  and stack[0].get("line") == 13, "runtime error stack missing")
        for scene, frame, code in (("quit_scene", 5, 3), ("quit_scene_7", 8, 7)):
            scenario = scene
            if not (project / (scene + ".tscn")).is_file():
                check(False, "second quit fixture missing")
                continue
            data, _ = run({"scene": "res://" + scene + ".tscn", "duration": frame / 60,
                           "probes": [{"path": "GameState.frames"}, {"path": ".:_count"}]})
            verify(playtest_terminal, data, frame, "exited", ("GameState.frames", ".:_count"))
            check(data.get("exit_code") == code, "exit differs")
        scenario = "bounded-log"
        data, _ = run({"duration": 0.5, "log_limit_bytes": 1})
        check(data.get("truncated") and sum(len(s.encode("utf-8")) for s in data["log"]) <= 1,
              "explicit log budget was not enforced")
        scenario = "timeout"
        data, _ = run({"duration": 600, "timeout": 2, "fps": 240,
                       "probes": [{"path": "GameState.frames", "every": 0.25}]})
        check(data.get("ended_by") == "timeout", "timeout differs")
        for label, bad, args in (
            ("bad-log-budget", "log_limit_bytes", {"log_limit_bytes": 3145729}),
            ("bad-probe", "Player:positoin:x", {"probes": [{"path": "Player:positoin:x"}]}),
            ("bad-action", "missing_action", {"timeline": [{"t": 0, "action": "missing_action"}]}),
            ("bad-until", "GameState.missing", {"until": {"path": "GameState.missing", "op": "==", "value": 1}})):
            scenario = label
            _, result = run({"duration": 5, **args}, refusal="bad_argument")
            check(bad in json.dumps(result), "refusal target unnamed")
        scenario = "queued-run"
        data, control = run({"duration": 1}, "queued-run")
        result = (control or {}).get("result", {})
        check("error" not in (control or {}) and result.get("isError") is True
              and protocol_error_code(result) == "bad_argument", "queued run validation differs")
        check(data.get("ended_by") == "duration" and data.get("frames") == 60
              and data.get("seconds") == 1, "original run changed")
        scenario = "stop-after-finish"
        data, control = run({"duration": 1, "probes": [{"path": "GameState.frames"}]}, "stop-after-finish")
        verify(playtest_terminal, data, 60, "duration", ("GameState.frames",))
        check(playtest_reply(control or {}).get("stopped") is False, "natural finish relabelled by stop")
        scenario = "allow-list"
        data, control = run({"duration": 600, "timeout": 30,
                             "probes": [{"path": "GameState.frames", "every": 0.25}]}, "allow-list")
        check(data.get("ended_by") == "stopped" and playtest_reply(control or {}).get("stopped") is True,
              "allow-list stop failed")
        scenario = "stop"
        data, control = run({"duration": 600, "timeout": 30, "fps": 240,
                             "probes": [{"path": "GameState.frames", "every": 0.25}]}, "game_stop")
        stopped = playtest_reply(control or {})
        check(stopped.get("stopped") is True and stopped.get("run_id") == data.get("run_id"),
              "stop acknowledgement differs")
        check(data.get("ended_by") == "stopped", "stop differs")
        game_calls()
    except PlaytestFailure as error:
        problems.append(scenario + ": " + str(error))
    except Exception:
        problems.append(scenario + ": operation failed")
    finally:
        if c is not None:
            try:
                check(c.close() == 0, "launcher shutdown failed")
            except Exception:
                problems.append("cleanup: launcher job termination failed")
        if workspace is not None and initial is not None:
            try:
                check(protocol_snapshot(workspace) == initial, "shutdown changed workspace")
                check(protocol_snapshot(project) == fixture, "shutdown changed source")
            except Exception:
                problems.append("cleanup: shutdown snapshot failed")
    return problems


def gate_playtest(cfg: rah_build.Config, tmp: Path) -> None:
    from .audio_exit import check_audio_exit

    problems = playtest_suite(cfg, tmp)
    other = tmp / "physics-30"
    other.mkdir(exist_ok=True)
    problems.extend(playtest_suite(cfg, other, 30))
    problems.extend(check_audio_exit(cfg, tmp))
    record("playtest", not problems, "; ".join(dict.fromkeys(problems)) if problems else
           "WAV tones, silence and active playback at exit, isolated groups, player plans, loopback readiness, replication, recovery, outcomes, physics rates, exact repeats, termination, refusals, launch arguments and unchanged files match")
