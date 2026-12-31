"""Check player shutdown while a WAV is still playing, with and without capture."""

from __future__ import annotations

from pathlib import Path
import array
import hashlib
import math
import re
import wave

import rah_build  # noqa: E402

from .common import canonical, fresh_fixture, initialize, start_client
from .playtest import PlaytestFailure, playtest_job_pids, playtest_reply, playtest_rows
from .protocol import protocol_snapshot

TONE_RATE = 44100
LOG_BYTES = 262144
# Any shutdown diagnostic fails, not only the known retained-audio lines.
DIAGNOSTIC = re.compile(r"ObjectDB|still in use|leaked|orphan|RID allocations|ERROR:|WARNING:|SCRIPT ERROR", re.I)

SCRIPT = """extends Node

@export var mode := "active"
var frames := 0


func _ready() -> void:
\tvar wav := load("res://tone.wav") as AudioStreamWAV
\t$Once.stream = wav.duplicate()
\twav.loop_mode = AudioStreamWAV.LOOP_FORWARD
\twav.loop_end = int(wav.get_length() * wav.mix_rate)
\t$Loop.stream = wav
\t$Emitter.stream = wav
\tif mode == "orphan":
\t\t# Deliberately retain a second reference outside the scene tree.
\t\tvar orphan := AudioStreamPlayer.new()
\t\torphan.stream = wav
\tif mode != "quiet":
\t\t$Once.play()
\t\t$Loop.play()
\t\t$Emitter.play()


func _physics_process(_delta: float) -> void:
\tframes += 1
\tif mode == "stopped" and frames == 30:
\t\t$Once.stop()
\t\t$Loop.stop()
\t\t$Emitter.stop()
\tif mode == "paused" and frames == 30:
\t\t$Loop.stream_paused = true
\t\t$Emitter.stream_paused = true
\tif mode == "quit" and frames == 45:
\t\tget_tree().quit()
"""

SCENE = """[gd_scene load_steps=2 format=3]

[ext_resource type="Script" path="res://audio_exit.gd" id="1"]

[node name="AudioExit" type="Node"]
script = ExtResource("1")
mode = "{mode}"

[node name="Once" type="AudioStreamPlayer" parent="."]

[node name="Loop" type="AudioStreamPlayer2D" parent="."]

[node name="Camera" type="Camera3D" parent="."]

[node name="Emitter" type="AudioStreamPlayer3D" parent="."]
position = Vector3(0, 0, -3)
"""


def audio_exit_fixture(tmp: Path) -> Path:
    """Disposable project with the playing scene as its default."""
    project = fresh_fixture(tmp, "audio-exit-project")
    settings = project / "project.godot"
    settings.write_text(settings.read_text().replace('"res://main.tscn"', '"res://active.tscn"'))
    audio_exit_files(project)
    return project


def audio_exit_files(project: Path) -> None:
    """A one-shot player plus 2D and 3D players looping the same imported WAV."""
    (project / "audio_exit.gd").write_text(SCRIPT)
    for mode in ("active", "quiet", "stopped", "paused", "quit", "orphan"):
        (project / f"{mode}.tscn").write_text(SCENE.format(mode=mode))
    # A whole number of cycles with headroom for the three simultaneous players.
    frames = TONE_RATE // 4
    pcm = array.array("h", (int(8192 * math.sin(2 * math.pi * 440 * i / TONE_RATE)) for i in range(frames)))
    with wave.open(str(project / "tone.wav"), "wb") as out:
        out.setnchannels(1)
        out.setsampwidth(2)
        out.setframerate(TONE_RATE)
        out.writeframes(pcm.tobytes())


def audio_exit_clean(data: dict, label: str) -> None:
    if not (data.get("exit_code") == 0 and data.get("errors") == [] and data.get("warnings") == []):
        raise PlaytestFailure(label + ": run errors, warnings or exit code")
    log = data.get("log")
    if (not isinstance(log, list) or not (log or data.get("scripted_complete"))
            or not 0 < data.get("log_bytes", 0) <= LOG_BYTES or data.get("truncated") or data.get("encoder_truncated")):
        raise PlaytestFailure(label + ": engine log missing or truncated")
    if any(DIAGNOSTIC.search(line) for line in log):
        raise PlaytestFailure(label + ": shutdown diagnostic in engine log")


def audio_exit_orphan(data: dict) -> None:
    """A leak outside the scene must still reach the final log, even with exit code zero."""
    # The stack frame for the first warning also mentions ObjectDB.
    diagnostics = [line.strip() for line in data["log"] if DIAGNOSTIC.search(line)
                   and not line.lstrip().startswith("at: ")]
    if (data["exit_code"] != 0 or data["ended_by"] != "duration" or data.get("truncated")
            or data.get("encoder_truncated") or not 0 < data.get("log_bytes", 0) <= LOG_BYTES
            or len(diagnostics) != 2 or not diagnostics[0].startswith("WARNING: ObjectDB instances leaked at exit")
            or not diagnostics[1].startswith("ERROR: 1 resources still in use at exit")):
        raise PlaytestFailure("unexpected diagnostics in the orphan control")


def audio_exit_pcm(data: dict, label: str) -> tuple[bytes, int, dict]:
    audio = data.get("audio")
    if not isinstance(audio, dict):
        raise PlaytestFailure(label + ": audio result missing")
    path = Path(audio["path"])
    raw = path.read_bytes()
    if hashlib.sha256(raw).hexdigest() != audio["sha256"]:
        raise PlaytestFailure(label + ": WAV digest differs")
    with wave.open(str(path), "rb") as wav:
        rate = wav.getframerate()
        fps = data["physics_fps"]
        ok = (wav.getnchannels() == audio["channels"] == 2 and wav.getsampwidth() == 2
              and wav.getnframes() == audio["sample_frames"] == (data["frames"] * rate + fps // 2) // fps
              and rate == audio["sample_rate"])
        pcm = wav.readframes(wav.getnframes())
    if not ok:
        raise PlaytestFailure(label + ": captured length or format differs")
    if not math.isclose(audio_exit_peak(pcm), audio["peak"], abs_tol=1 / 32768):
        raise PlaytestFailure(label + ": reported peak differs from PCM")
    return pcm, rate, audio


def audio_exit_peak(pcm: bytes) -> float:
    samples = array.array("h", pcm)
    return max(map(abs, samples), default=0) / 32768


def check_audio_exit(cfg: rah_build.Config, tmp: Path) -> list[str]:
    """Require clean shutdown and identical captured prefixes across the different exits."""
    problems, c = [], None
    workspace = initial = None
    scenario = "setup"
    try:
        project = audio_exit_fixture(tmp)
        fixture = protocol_snapshot(project)
        c = start_client(cfg, project, tmp / "audio-exit-data", "gate-audio-exit")
        initialize(c)
        info = playtest_reply(c.request("tools/call", {"name": "host_info", "arguments": {}}, timeout=900))
        value = info.get("project", {}).get("path")
        if info.get("ready") is not True or not isinstance(value, str) or canonical(value) == canonical(project):
            raise PlaytestFailure("workspace unavailable")
        workspace = Path(value)
        initial = protocol_snapshot(workspace)
        baseline = playtest_job_pids(c)
        probes = [{"path": path, "every": 0.25} for path in
                  (".:frames", "Loop:playing", "Emitter:playing", "Loop:stream_paused", "Once:playing")]

        def call(tool, **args):
            return playtest_reply(c.request("tools/call", {"name": tool, "arguments": args}, timeout=90))

        def verify(label, data):
            if playtest_job_pids(c) != baseline:
                raise PlaytestFailure("game process survived the result")
            try:
                audio_exit_clean(data, label)
            except PlaytestFailure as error:
                problems.append(str(error))
            if protocol_snapshot(workspace) != initial or protocol_snapshot(project) != fixture:
                problems.append(label + ": files changed")

        def run(label, scene, duration, capture=True, **extra):
            nonlocal scenario
            scenario = label
            arguments = {"scene": f"res://{scene}.tscn", "duration": duration, "fps": 60,
                         "probes": probes, "log_limit_bytes": LOG_BYTES, **extra}
            if capture:
                arguments["audio"] = {}
            data = call("game_run", **arguments)
            verify(label, data)
            return data

        def check(ok, label):
            if not ok:
                problems.append(scenario + ": " + label)

        # Ordinary Dummy run without capture: the plain duration exit with live streams.
        data = run("dummy", "active", 1, capture=False)
        values = playtest_rows(data)[-1]["values"]
        check(data.get("ended_by") == "duration" and values["Loop:playing"] and values["Emitter:playing"],
              "streams not active at exit")

        exact = run("capture", "active", 1)
        pcm, rate, _ = audio_exit_pcm(exact, "capture")
        rows = playtest_rows(exact)
        tail = pcm[-(rate // 120) * 4:]
        check(exact["ended_by"] == "duration" and exact["frames"] == 60 and rows[-1]["frame"] == 60
              and rows[-1]["values"]["Loop:playing"] is True and rows[-1]["values"]["Emitter:playing"] is True
              and rows[-1]["values"]["Once:playing"] is False and audio_exit_peak(tail) > 0.05,
              "final chosen sample is not active")

        longer = run("extra-time", "active", 1.5)
        long_pcm, long_rate, _ = audio_exit_pcm(longer, "extra-time")
        long_rows = playtest_rows(longer)
        check(long_rate == rate and long_pcm[:len(pcm)] == pcm, "extra-time prefix differs")
        check(long_rows[:len(rows)] == rows and longer["frames"] == 90, "extra-time timeline or probes differ")

        condition = {"path": ".:frames", "op": ">=", "value": 45}
        until = run("until", "active", 5, until=condition)
        until_pcm, _, _ = audio_exit_pcm(until, "until")
        check(until["ended_by"] == "until" and until["frames"] == 45 and until_pcm == pcm[:len(until_pcm)]
              and playtest_rows(until) == [r for r in rows if r["frame"] <= 45]
              and playtest_rows(until)[-1]["values"]["Loop:playing"] is True, "until stop differs")

        quiet = run("quiet", "quiet", 1)
        quiet_pcm, _, quiet_audio = audio_exit_pcm(quiet, "quiet")
        check(audio_exit_peak(quiet_pcm) == 0 and quiet_audio["silent"] is True
              and playtest_rows(quiet)[-1]["values"]["Loop:playing"] is False, "quiet control not silent")

        # Streams stopped before the exit: same start, silent end.
        stopped = run("stopped-before", "stopped", 1)
        stop_pcm, _, _ = audio_exit_pcm(stopped, "stopped-before")
        head = rate * 2 // 5 * 4
        check(stop_pcm[:head] == pcm[:head] and audio_exit_peak(stop_pcm[-(rate // 5) * 4:]) == 0
              and playtest_rows(stopped)[-1]["values"]["Loop:playing"] is False, "stopped control differs")

        paused = run("paused", "paused", 1)
        paused_pcm, _, _ = audio_exit_pcm(paused, "paused")
        check(paused_pcm[:head] == pcm[:head] and audio_exit_peak(paused_pcm[-(rate // 5) * 4:]) == 0
              and playtest_rows(paused)[-1]["values"]["Loop:stream_paused"] is True, "pause control differs")

        early = run("quit", "quit", 5)
        early_pcm, _, _ = audio_exit_pcm(early, "quit")
        check(early["ended_by"] == "exited" and early["frames"] == 45 and early_pcm == until_pcm,
              "scene quit changed the capture")

        # The threaded driver runs on wall time. Only the looping players have a deterministic lifetime.
        short = run("dummy-until", "active", 5, capture=False, until=condition)
        check(short["ended_by"] == "until" and short["frames"] == 45
              and playtest_rows(short)[-1]["values"]["Loop:playing"], "early stop differs")
        held = run("dummy-paused", "paused", 1, capture=False)
        check(playtest_rows(held)[-1]["values"]["Loop:stream_paused"], "stream was not paused")

        for scenario, options in (("game-stop", {"audio": {}}), ("dummy-stop", {})):
            start = call("game_run", interactive="start", duration=10, probes=probes,
                         log_limit_bytes=LOG_BYTES, **options)
            step = call("game_run", interactive="step", run_id=start["run_id"], frames=45)
            check(step["frames"] == 45 and step["values"]["Loop:playing"], "stream stopped before game_stop")
            check(call("game_stop")["stopped"], "game_stop was ignored")
            final = call("game_run", interactive="inspect", run_id=start["run_id"])
            verify(scenario, final)
            check(final["ended_by"] == "stopped" and final["frames"] == 45, "game_stop changed the frame")
            if options:
                check(audio_exit_pcm(final, scenario)[0] == until_pcm, "game_stop changed the capture")

        # Exercise the network acknowledgement barrier with one manual and one threaded mixer.
        scenario = "loopback"
        pair = call("game_run", duration=0.75, instances=["host", "guest"], network={"host": "host"},
                    plans=[{"instance": "guest", "audio": {}}], probes=probes, log_limit_bytes=LOG_BYTES)
        host, guest = pair["instances"]
        check(pair["network"]["status"] == "ready" and "audio" not in host, "group setup differs")
        for member in (host, guest):
            verify(member["instance"], member)
            check(member["ended_by"] == "duration" and member["frames"] == 45
                  and playtest_rows(member)[-1]["values"]["Loop:playing"], "group playback ended early")
        check(audio_exit_pcm(guest, "guest")[0] == until_pcm, "group capture differs")
        scenario = "orphan"
        orphan = call("game_run", scene="res://orphan.tscn", duration=1, audio={}, log_limit_bytes=LOG_BYTES)
        audio_exit_orphan(orphan)
        check(playtest_job_pids(c) == baseline, "game process survived the result")
    except PlaytestFailure as error:
        problems.append(str(error))
    except Exception:
        problems.append(scenario + ": operation failed")
    finally:
        if c is not None:
            try:
                if c.close() != 0:
                    problems.append("cleanup: launcher shutdown failed")
            except Exception:
                problems.append("cleanup: launcher job termination failed")
        if initial is not None:
            try:
                if protocol_snapshot(workspace) != initial or protocol_snapshot(project) != fixture:
                    problems.append("audio shutdown changed files")
            except Exception:
                problems.append("audio shutdown snapshot failed")
    return problems
