"""Playtest gate orchestration and adversarial failures without starting an editor."""
import copy
import os
import math
import shutil
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_gates as gates
import rah_run
from gates.audio_exit import audio_exit_clean, audio_exit_orphan
from gates.playtest import playtest_outage_sample


def success(data):
    return {"result": {"structuredContent": data}}


def refusal(code, **details):
    return {"result": {"isError": True, "structuredContent": {
        "details": {"code": code, **details}}}}


def row(frame, **values):
    return {"frame": frame, "t": frame / 60, "values": values}


def data(frames=60, reason="duration", values=None):
    return {"run_id": "fresh", "frames": frames, "seconds": frames / 60,
            "ended_by": reason, "exit_code": 0, "fps": 60, "physics_fps": 60, "errors": [], "warnings": [],
            "probes": [row(frames, **(values or {"GameState.frames": frames}))]}


def trace(rows):
    def record(msg, payload):
        return {"session": 2, "msg": msg, "data": payload}
    return [record("set_pid", [3]), record("output", [{"type": "PackedStringArray", "text": 'PackedStringArray("RAH_FIXTURE_START")'}]),
            record("rah:ready", ["fresh", 3]), record("rah:configured", ["fresh", 0]),
            record("output", [["RAH_FIXTURE_PHYSICS 1"]])] + [
                record("rah:probe", ["fresh", r]) for r in rows]


class HelperTests(unittest.TestCase):
    def test_recovery_uses_each_peers_outage_before_the_score_deadline(self):
        samples = [row(f, peers=2 if f < 33 else 3, score=int(f >= 30)) for f in range(24, 37)]
        # A server that saw the rejoin at 33 already has a full roster at 36.
        self.assertEqual(playtest_outage_sample(samples, 8, 33, 36), {"peers": 2, "score": 1})
        self.assertIs(playtest_outage_sample(samples, 11, 50, 36), samples[-1]["values"])
        # A score first seen at the rejoin cannot satisfy the in-outage check.
        self.assertEqual(playtest_outage_sample(samples, 8, 30, 36)["score"], 0)
        for left, joined, deadline in ((32, 33, 36), (8, 24, 36), (10, 50, 37), (36, 50, 36)):
            with self.subTest(left=left, joined=joined, deadline=deadline), self.assertRaises(gates.PlaytestFailure):
                playtest_outage_sample(samples, left, joined, deadline)

    def test_motion_rejects_constant_reversed_scaled_and_non_numeric(self):
        events = [{"t": 0, "action": "move_left"}]
        good = {"probes": [row(f, **{"Player:position:x": -f * 200 / 60}) for f in (0, 15, 30)]}
        gates.playtest_motion(good, events, [0, 15, 30])
        wrong_time = copy.deepcopy(good)
        wrong_time["probes"][1]["t"] += 0.01
        with self.assertRaises(gates.PlaytestFailure):
            gates.playtest_motion(wrong_time, events, [0, 15, 30])
        for convert in (lambda x: 0, lambda x: -x, lambda x: x * 0.9,
                        lambda x: True, lambda x: float("nan")):
            wrong = copy.deepcopy(good)
            for r in wrong["probes"]:
                r["values"]["Player:position:x"] = convert(r["values"]["Player:position:x"])
            with self.assertRaises(gates.PlaytestFailure):
                gates.playtest_motion(wrong, events, [0, 15, 30])

    def test_delays_releases_reversal_and_at_cadence(self):
        events = [{"t": 0.25, "action": "move_right"},
                  {"t": 0.5, "action": "move_right", "pressed": False},
                  {"t": 0.75, "action": "move_left"},
                  {"t": 1, "action": "move_left", "pressed": False}]
        frames = [0, 15, 30, 45, 60, 75]
        good = {"probes": [row(f, **{"Player:position:x": x})
                           for f, x in zip(frames, [0, 0, 50, 50, 0, 0])]}
        gates.playtest_motion(good, events, frames)
        for positions in ([0, 0, 50, 100, 100, 100], [0, 50, 100, 100, 50, 50]):
            wrong = {"probes": [row(f, **{"Player:position:x": x}) for f, x in zip(frames, positions)]}
            with self.assertRaises(gates.PlaytestFailure):
                gates.playtest_motion(wrong, events, frames)
        with self.assertRaises(gates.PlaytestFailure):
            gates.playtest_motion({"probes": good["probes"][1:]}, events, frames)

    def test_until_exact_and_error_continuation(self):
        gates.playtest_terminal(data(17, "until"), 17, "until", ("GameState.frames",))
        for wrong in (data(18, "until"), data(17, "duration"),
                      data(17, "until", {"GameState.frames": 16})):
            with self.assertRaises(gates.PlaytestFailure):
                gates.playtest_terminal(wrong, 17, "until", ("GameState.frames",))
        good = data(values={"GameState.frames": 60, ".:_count": 60})
        gates.playtest_terminal(good, 60, "duration", ("GameState.frames", ".:_count"))
        for wrong in (data(10), data(values={"GameState.frames": 60, ".:_count": 10})):
            with self.assertRaises(gates.PlaytestFailure):
                gates.playtest_terminal(wrong, 60, "duration", ("GameState.frames", ".:_count"))

    def test_transition_must_be_final_frame(self):
        good = data(17, "until")
        good["probes"] = [row(f, **{"GameState.result": "win" if f == 17 else ""}) for f in range(18)]
        gates.playtest_transition(good, "win")
        good["probes"][-2]["values"]["GameState.result"] = "win"
        with self.assertRaises(gates.PlaytestFailure):
            gates.playtest_transition(good, "win")

    def test_provenance_rejects_stale_identity_session_and_rows(self):
        good = data()
        records = trace(good["probes"])
        gates.playtest_trace(good, records, 3, "fresh")
        variants = []
        stale = copy.deepcopy(records); stale[-1]["data"][0] = "old"; variants.append(stale)
        stale = copy.deepcopy(records); stale[-1]["session"] = 4; variants.append(stale)
        stale = copy.deepcopy(records); stale[-1]["data"][1]["values"]["GameState.frames"] = 59; variants.append(stale)
        stale = copy.deepcopy(records); stale[2]["data"][1] = 9; variants.append(stale)
        variants.append(records[1:])
        variants.append(records[:1] + records[2:])
        for wrong in variants:
            with self.assertRaises(gates.PlaytestFailure):
                gates.playtest_trace(good, wrong, 3, "fresh")
        with self.assertRaises(gates.PlaytestFailure):
            gates.playtest_trace({**good, "run_id": "old"}, records, 3, "fresh")

    def test_validation_uses_fixture_physics_not_only_agent_ticks(self):
        records = trace([])[:3] + [{"session": 2, "msg": "rah:invalid", "data": ["fresh", {}]}]
        gates.playtest_trace(None, records, 3, "fresh", True)
        for extra in ({"session": 2, "msg": "output", "data": [["RAH_FIXTURE_PHYSICS 1"]]},
                      {"session": 2, "msg": "rah:tick", "data": ["fresh", 1]}):
            with self.assertRaises(gates.PlaytestFailure):
                gates.playtest_trace(None, records + [extra], 3, "fresh", True)

    def test_intervention_rejects_relabelled_natural_end_and_late_timeout(self):
        for reason in ("timeout", "stopped"):
            gates.playtest_intervention(data(40, reason), reason, 1.1, 1, True)
            for wrong, elapsed, progress in ((data(36000, reason), 1.1, True),
                                             (data(0, reason), 1.1, False),
                                             (data(40, "duration"), 1.1, True),
                                             (data(40, reason), 1.1, False)):
                with self.assertRaises(gates.PlaytestFailure):
                    gates.playtest_intervention(wrong, reason, elapsed, 1, progress)
        for elapsed in (0.2, 14):
            with self.assertRaises(gates.PlaytestFailure):
                gates.playtest_intervention(data(40, "timeout"), "timeout", elapsed, 1, True)

    def test_trace_rejects_relabelled_early_exit(self):
        for reason in ("timeout", "stopped"):
            result = data(30, reason)
            records = trace(result["probes"])
            for message in ("rah:finished", "rah:exiting"):
                with self.assertRaisesRegex(gates.PlaytestFailure, "relabelled"):
                    gates.playtest_trace(result, records + [{"session": 2, "msg": message,
                        "data": ["fresh", {"frames": 30}]}], 3, "fresh")

    def test_actual_exit_code_wins(self):
        gates.playtest_exit({"exit_code": 7}, 7, 7)
        for result, actual, expected in ((3, 7, 7), (7, 7, 3), (True, 1, None), (3, 3, 0)):
            with self.assertRaises(gates.PlaytestFailure):
                gates.playtest_exit({"exit_code": result}, actual, expected)

    def test_launch_effective_options_and_exact_cap(self):
        args = ["editor", "--headless", "--audio-driver", "Dummy", "--fixed-fps", "60",
                "--skip-breakpoints", "--ignore-error-breaks", "--rah-game", "fresh", "--quit-after", "302"]
        self.assertTrue(gates.playtest_args_valid(args, run_id="fresh"))
        for wrong in (args[:-1] + ["300"], args + ["--fixed-fps", "30"],
                      args + ["--audio-driver", "Other"], args + ["--rah-game", "old"],
                      args + ["--quit-after", "999"], args + ["-d"], args + ["--windowed"]):
            self.assertFalse(gates.playtest_args_valid(wrong))
        self.assertFalse(gates.playtest_args_valid(args, run_id="old"))

    def test_30hz_timing_and_render_cap_are_independent(self):
        result = data(17, "until")
        result.update(seconds=17 / 30, physics_fps=30, fps=100)
        result["probes"] = [{"frame": f, "t": f / 30,
                             "values": {"Player:position:x": f * 200 / 30, "GameState.frames": f}}
                            for f in (0, 3, 6, 9, 12, 15, 17)]
        gates.playtest_motion(result, [{"t": 0, "action": "move_right"}], [0, 3, 6, 9, 12, 15, 17], 30)
        gates.playtest_terminal(result, 17, "until", ("GameState.frames",), 30)
        for bad in (60, 100):
            with self.assertRaises(gates.PlaytestFailure):
                gates.playtest_motion(result, [{"t": 0, "action": "move_right"}], [0, 3, 6, 9, 12, 15, 17], bad)
            with self.assertRaises(gates.PlaytestFailure):
                gates.playtest_terminal(result, 17, "until", (), bad)
        args = ["--headless", "--audio-driver", "Dummy", "--fixed-fps", "100",
                "--skip-breakpoints", "--ignore-error-breaks", "--rah-game", "fresh", "--quit-after", "506"]
        self.assertTrue(gates.playtest_args_valid(args, 5.01, 100, "fresh", 30))
        self.assertFalse(gates.playtest_args_valid(args[:-1] + ["503"], 5.01, 100, "fresh", 30))

    def test_graceful_stop_trace_and_natural_finish_are_distinguished(self):
        result = data(30, "stopped")
        records = trace(result["probes"])
        records.append({"session": 2, "msg": "rah:finished", "data": ["fresh", {"ended_by": "stopped"}]})
        gates.playtest_trace(result, records, 3, "fresh")
        records[-1]["data"][1]["ended_by"] = "duration"
        with self.assertRaisesRegex(gates.PlaytestFailure, "relabelled"):
            gates.playtest_trace(result, records, 3, "fresh")

    def test_probe_rows_reject_missing_or_malformed_data(self):
        for wrong in ({}, {"probes": []}, {"probes": [{}]}, {"probes": [row(True)]}):
            with self.assertRaises(gates.PlaytestFailure):
                gates.playtest_rows(wrong)


class ExchangeTests(unittest.TestCase):
    def exchange(self, leak=False, wrong_code=False, stale=False, stop=False):
        run = data(15, "stopped" if stop else "duration")
        sent, pending = [], []
        live, ended, stopped = True, False, False
        records = trace(run["probes"])
        def send(method, params):
            nonlocal stopped
            sent.append(params["name"])
            rid = len(sent)
            if params["name"] == "game_run":
                if not stop:
                    pending.append({"id": rid, **success(run)})
            elif params["name"] == "debug_read":
                since = params["arguments"]["since"]
                batch = records if since == 1 else []
                pending.append({"id": rid, **success({"records": batch, "next": 10, "truncated": False})})
            elif params["name"] == "game_stop":
                stopped = True
                pending.extend([{"id": rid, **success({"stopped": True, "run_id": "fresh"})},
                                {"id": 1, **success(run)}])
            return rid
        def wait(pred, timeout):
            nonlocal live, ended
            result = pending.pop(0)
            if result["id"] == 1 or (stop and stopped):
                live = leak
                ended = True
            self.assertTrue(pred(result))
            return result
        client = SimpleNamespace(send=send, wait_for=wait,
                                 request=lambda *a, **k: success({"seq": 1}))
        process = SimpleNamespace(close=lambda: None, exit_code=lambda: 3 if wrong_code else 0)
        args = ["--rah-game", "old" if stale else "fresh"]
        with patch.object(gates, "playtest_job_pids", side_effect=lambda c: {1, 2, 3} if live else {1, 2}), \
             patch.object(gates, "playtest_process_args", return_value=args), \
             patch.object(gates, "playtest_args_valid", return_value=True), \
             patch.object(gates, "PlaytestProcess", return_value=process):
            result = gates.playtest_exchange(client, {1, 2}, {"duration": 600 if stop else 0.25},
                                             "game_stop" if stop else None)
        return result, sent

    def test_correlates_trace_and_waits_for_progress_before_stop(self):
        self.exchange()
        _, sent = self.exchange(stop=True)
        self.assertLess(sent.index("debug_read"), sent.index("game_stop"))

    def test_rejects_alive_at_response_wrong_exit_and_stale_run(self):
        for fault, message in (("leak", "survived"), ("wrong_code", "exit code"), ("stale", "identity")):
            with self.subTest(fault=fault), self.assertRaisesRegex(gates.PlaytestFailure, message):
                self.exchange(**{fault: True})

    def test_rounded_endpoint_refusal_without_launch(self):
        for event_time in (1.009, 1.0):
            pending = []
            counter = 0
            def send(method, params):
                nonlocal counter
                counter += 1
                payload = refusal("bad_argument", target="timeline") if params["name"] == "game_run" else success({
                    "records": [], "next": 2, "truncated": False})
                pending.append({"id": counter, **payload})
                return counter
            client = SimpleNamespace(send=send, wait_for=lambda pred, timeout: pending.pop(0),
                                     request=lambda *a, **k: success({"seq": 1}))
            with patch.object(gates, "playtest_job_pids", return_value={1, 2}):
                args = {"duration": 1.01, "timeline": [{"t": event_time, "action": "move_right"}]}
                if event_time == 1.009:
                    reply, _ = gates.playtest_exchange(client, {1, 2}, args)
                    self.assertTrue(reply["result"]["isError"])
                else:
                    with self.assertRaisesRegex(gates.PlaytestFailure, "launch not observed"):
                        gates.playtest_exchange(client, {1, 2}, args)

    def test_paginated_trace_and_explicit_loss_diagnostics(self):
        run = data(1200)
        run["probes"] = [row(f, **{"GameState.frames": f}) for f in range(1201)]
        records = trace(run["probes"])
        for failure in (None, "truncated", "encoder_truncated"):
            with self.subTest(failure=failure):
                pending, cursors = [], []
                live = True
                counter = 0
                def send(method, params):
                    nonlocal counter
                    counter += 1
                    if params["name"] == "game_run":
                        pending.append({"id": counter, **success(run)})
                    else:
                        args = params["arguments"]
                        cursors.append(args["since"])
                        offset = args["since"] - 1
                        batch = records[offset:offset + args["limit"]]
                        payload = {"records": batch, "next": offset + len(batch) + 1, "truncated": False}
                        if failure:
                            payload[failure] = True
                        pending.append({"id": counter, **success(payload)})
                    return counter
                def wait(pred, timeout):
                    nonlocal live
                    reply = pending.pop(0)
                    if reply["id"] == 1:
                        live = False
                    self.assertTrue(pred(reply))
                    return reply
                client = SimpleNamespace(send=send, wait_for=wait,
                    request=lambda *a, **k: success({"seq": 1}))
                process = SimpleNamespace(close=lambda: None, exit_code=lambda: 0)
                with patch.object(gates, "playtest_job_pids", side_effect=lambda c: {1, 2, 3} if live else {1, 2}), \
                     patch.object(gates, "playtest_process_args", return_value=["--rah-game", "fresh"]), \
                     patch.object(gates, "playtest_args_valid", return_value=True), \
                     patch.object(gates, "PlaytestProcess", return_value=process):
                    if failure:
                        with self.assertRaisesRegex(gates.PlaytestFailure, "evicted" if failure == "truncated" else "encoder"):
                            gates.playtest_exchange(client, {1, 2}, {"duration": 20})
                    else:
                        gates.playtest_exchange(client, {1, 2}, {"duration": 20})
                        self.assertEqual(cursors[:3], [1, 513, 1025])

    def test_stop_after_finished_and_allow_list_dispatch(self):
        for mode in ("stop-after-finish", "allow-list"):
            for fault in (None, "early-read", "late-allowed") if mode == "allow-list" else (None,):
                with self.subTest(mode=mode, fault=fault):
                    run = data(60 if mode == "stop-after-finish" else 30,
                               "duration" if mode == "stop-after-finish" else "stopped")
                    records = trace(run["probes"])
                    if mode == "stop-after-finish":
                        records.append({"session": 2, "msg": "rah:finished", "data": ["fresh", {"ended_by": "duration"}]})
                    pending, sent = [], []
                    live = True
                    blocked = None
                    def send(method, params):
                        nonlocal live, blocked
                        name = params.get("name", method)
                        sent.append(name)
                        rid = len(sent)
                        if name == "debug_read":
                            batch = records if params["arguments"]["since"] == 1 else []
                            pending.append({"id": rid, **success({"records": batch, "next": 10, "truncated": False})})
                        elif name == "config_warnings":
                            blocked = rid
                            if fault == "early-read":
                                pending.append({"id": rid, **success({})})
                        elif name == "game_stop":
                            live = False
                            pending.extend([{"id": rid, **success({"stopped": mode == "allow-list"})},
                                            {"id": 1, **success(run)}])
                            if blocked:
                                pending.append({"id": blocked, **success({})})
                        elif name != "game_run":
                            if fault == "late-allowed" and name == "ping":
                                live = False
                                pending.append({"id": 1, **success(run)})
                            pending.append({"id": rid, **({"result": {}} if name == "ping" else success({}))})
                        return rid
                    def wait(pred, timeout):
                        reply = pending.pop(0)
                        self.assertTrue(pred(reply))
                        return reply
                    client = SimpleNamespace(send=send, wait_for=wait,
                        request=lambda *a, **k: success({"seq": 1}))
                    process = SimpleNamespace(close=lambda: None, exit_code=lambda: 0)
                    with patch.object(gates, "playtest_job_pids", side_effect=lambda c: {1, 2, 3} if live else {1, 2}), \
                         patch.object(gates, "playtest_process_args", return_value=["--rah-game", "fresh"]), \
                         patch.object(gates, "playtest_args_valid", return_value=True), \
                         patch.object(gates, "PlaytestProcess", return_value=process):
                        if fault:
                            with self.assertRaisesRegex(gates.PlaytestFailure, "non-listed|allowed call"):
                                gates.playtest_exchange(client, {1, 2}, {"duration": 600}, mode)
                        else:
                            reply, stop = gates.playtest_exchange(client, {1, 2}, {"duration": 600}, mode)
                            self.assertEqual(gates.playtest_reply(reply)["ended_by"], run["ended_by"])
                            self.assertEqual(gates.playtest_reply(stop)["stopped"], mode == "allow-list")
                            if mode == "allow-list":
                                self.assertLess(sent.index("config_warnings"), sent.index("ping"))
                                self.assertLess(sent.index("handoff_status"), sent.index("game_stop"))

    @unittest.skipUnless(os.name == "nt", "Windows process APIs")
    def test_native_handle_and_argument_reader(self):
        job = gates.ProcessJob()
        process = handle = None
        try:
            process = job.start([sys.executable, "-c", "import time; time.sleep(30)"])
            handle = gates.PlaytestProcess(process.pid)
            self.assertEqual(gates.playtest_job_pids(SimpleNamespace(job=job)), {process.pid})
            self.assertIn("import time; time.sleep(30)", gates.playtest_process_args(process.pid))
            with self.assertRaisesRegex(gates.PlaytestFailure, "survived"):
                handle.exit_code()
            process.terminate()
            process.wait(timeout=10)
            self.assertEqual(handle.exit_code(), process.returncode)
        finally:
            if handle:
                handle.close()
            job.close()
            if process:
                process.wait(timeout=10)


class GateTests(unittest.TestCase):
    def run_gate(self, fault=None):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            workspace = gates.fresh_fixture(root, "workspace", "playtest")
            client = SimpleNamespace(proc=SimpleNamespace(pid=1))
            calls, reports, batches = [], [], []
            def request(method, params=None, **kwargs):
                if method == "tools/list":
                    return {"result": {"tools": [{"name": n, "annotations": {
                        "readOnlyHint": fault != "annotation", "openWorldHint": False}}
                        for n in ("game_run", "game_stop", "host_info", "debug_mark", "debug_read")]}}
                if params["name"] == "game_run":
                    return refusal("bad_argument", reason="unordered", previous_t=0.2,
                                   unordered_indices=[1, 2], guidance="Sort the timeline.")
                return success({"ready": True, "pid": 2, "project": {"path": str(workspace)}})
            def close():
                client.closed = True
                if fault == "shutdown":
                    (workspace / "shutdown.txt").write_text("changed")
                return int(fault == "close")
            client.request, client.close = request, close
            def exchange(c, baseline, args, interrupt=None, physics_fps=60):
                calls.append((copy.deepcopy(args), interrupt))
                self.assertTrue(all(0 <= t <= args["duration"]
                                    for probe in args.get("probes", []) for t in probe.get("at", [])))
                if fault == "exception":
                    raise ValueError("private diagnostic")
                encoded = str(args)
                if args.get("log_limit_bytes", 0) > 3145728:
                    return refusal("bad_argument", target="log_limit_bytes"), None
                for name in ("positoin", "missing_action", "GameState.missing", "missing_game_tool"):
                    if name in encoded:
                        return refusal("wrong" if fault == "refusal" else "bad_argument", target=encoded), None
                if any(math.floor(e["t"] * physics_fps + 0.5) >= math.ceil(args["duration"] * physics_fps) for e in args.get("timeline", [])):
                    return refusal("bad_argument", target="timeline"), None
                frame = math.ceil(args["duration"] * physics_fps)
                reason, outcome = "duration", ""
                scene = args.get("scene", "")
                if "until" in args:
                    reason = "until"
                    frame = 17 if args["until"]["path"] == "GameState.frames" else 84
                    if frame == 84:
                        outcome = "win" if args["timeline"][0]["action"] == "move_right" else "loss"
                if "quit_scene" in scene:
                    reason = "exited"
                if "timeout" in args:
                    reason, frame = "timeout", 30
                if interrupt in ("game_stop", "allow-list"):
                    reason, frame = "stopped", 30
                result = data(frame, reason)
                result["run_id"] = "run-" + str(len(calls))
                result["fps"] = args.get("fps", physics_fps)
                result["physics_fps"] = 60 if fault == "physics-rate" else physics_fps
                result["seconds"] = frame / physics_fps
                result["until_value"] = outcome if outcome else 17 if reason == "until" else None
                result["exit_code"] = (7 if "_7" in scene else 3) if reason == "exited" else 0
                result["game_tools"] = ["playtest_state"]
                result["calls"] = [
                    {"t": e["t"], "frame": round(e["t"] * physics_fps), "tool": e["call"],
                     "result": {"frames": round(e["t"] * physics_fps), "pressed": e["t"] == 0}}
                    for e in args.get("timeline", []) if "call" in e]
                if fault == "game-calls" and result["calls"]:
                    result["calls"][0]["result"]["pressed"] = False
                if fault == "game-tools":
                    result["game_tools"] = []
                samples = {}
                for probe in args.get("probes", []):
                    path = probe["path"]
                    if "every" in probe:
                        frames = list(range(0, frame, math.floor(probe["every"] * physics_fps + 0.5))) + [frame]
                    elif "at" in probe:
                        frames = [math.floor(t * physics_fps + 0.5) for t in probe["at"]]
                    else:
                        frames = [frame]
                    for f in frames:
                        values = samples.setdefault(f, {})
                        if path == "GameState.result":
                            values[path] = outcome if f == frame else ""
                        elif path == "Player:position:x":
                            if len(args.get("timeline", [])) == 4:
                                values[path] = {0: 0, 15: 0, 30: 50, 45: 50, 60: 0, 75: 0}[f]
                            else:
                                direction = 1 if args.get("timeline", [{}])[0].get("action") == "move_right" else -1
                                values[path] = direction * max(0, f - math.floor(args.get("timeline", [{"t": 0}])[0]["t"] * physics_fps + 0.5)) * 200 / physics_fps if args.get("timeline") else 0
                        else:
                            values[path] = f
                result["probes"] = [{**row(f, **v), "t": f / physics_fps} for f, v in sorted(samples.items())]
                if args.get("log_limit_bytes") == 1:
                    result.update(log=[], truncated=fault != "log-budget")
                if "error_scene" in scene:
                    result["errors"] = [{"file": "res://scripts/error_on_frame.gd", "line": 13, "frame": 10,
                        "message": "runtime error", "stack": [{"file": "res://scripts/error_on_frame.gd", "line": 13}]}]
                    if fault == "error-stack":
                        result["errors"][0]["stack"] = []
                    if fault == "error-count":
                        result["errors"] *= 2
                    if fault == "error-counter":
                        result["probes"][-1]["values"][".:_count"] = 10
                if (fault == "repeat" and len(calls) == 3) or (fault == "repeat30" and physics_fps == 30 and len(calls) >= 3 and args == calls[-3][0]):
                    result["probes"][0]["values"]["Player:position:x"] += 0.000001
                if fault == "reused-run" and len(calls) == 2:
                    result["run_id"] = "run-1"
                if fault == "normal-exit" and reason == "duration":
                    result["exit_code"] = 3
                if fault == "warnings":
                    result["warnings"] = ["private diagnostic"]
                if fault == "workspace":
                    (workspace / "changed.txt").write_text("changed")
                control = None
                if interrupt == "queued-run":
                    control = refusal("wrong" if fault == "queued-run" else "bad_argument")
                if interrupt in ("game_stop", "allow-list"):
                    control = success({"stopped": fault != "stop-ack", "run_id": result["run_id"]})
                if interrupt == "stop-after-finish":
                    control = success({"stopped": fault == "stop-race"})
                client.last = result
                return success(result), control
            def offline(options, plans):
                if options.project.name == "persistent-project":
                    settings = (options.project / "project.godot").read_text()
                    self.assertNotIn("[autoload]", settings)
                    fps = plans[0]["fps"]
                    self.assertIn(f"common/physics_ticks_per_second={fps}", settings)
                    if hasattr(options, "plans"):
                        scale = 2 if "held_ticks += 2" in (options.project / "main.gd").read_text() else 1
                        results = []
                        for plan in plans:
                            probe = plan["probes"][-1]
                            self.assertEqual(probe["path"], "./.:held_ticks")
                            at, = probe["at"]
                            self.assertIn(at, (0.05, 0.1, 0.2))
                            tick = math.floor(at * fps + 0.5)
                            if plan["timeline"] and plan["timeline"][0]["action"] == "unknown_action":
                                results.append(dict(ok=False, error={"code": "bad_argument", "message": "unknown action"}))
                                continue
                            held = tick * scale if plan["timeline"] else 0
                            results.append(dict(ok=True, fps=fps, physics_fps=fps, frames=round(0.2 * fps),
                                                exit_code=0, ended_by="duration", errors=[], warnings=[],
                                                probes=[{"frame": tick, "t": tick / fps, "values": {"./.:held_ticks": held}}]))
                        return results
                    if plans[0]["probes"] == [{"path": ".:seen"}]:
                        self.assertTrue(options.persistent)
                        self.assertIn("static var starts", (options.project / "main.gd").read_text())
                        return [dict(ok=True, probes=[{"values": {".:seen": i + 1 if fault == "static" else 1}}])
                                for i in range(3)]
                    self.assertEqual([p["timeline"] for p in plans],
                                     [[{"t": 0, "action": "move_right"}], [], [{"t": 0, "action": "move_right"}]])
                    batches.append((fps, options.persistent))
                    results = []
                    for i, plan in enumerate(plans):
                        frames = round(plan["duration"] * fps)
                        probes = [{"frame": f, "t": f / fps, "values": {".:held_ticks": f if plan["timeline"] else 0}}
                                  for f in range(0, frames + 1, fps // 10)]
                        probes[-1]["values"][".:player_pid"] = 10 if options.persistent else 20 + i
                        result = dict(ok=True, fps=fps, physics_fps=fps, frames=frames, seconds=frames / fps,
                                      ended_by="duration", probes=probes,
                                      timing_ns={"player": 10 if options.persistent else 30})
                        if options.persistent and fault != "fallback":
                            result.update(batch_index=i, batch_size=len(plans))
                        results.append(result)
                    if fault == "no-input":
                        results[0]["probes"][-1]["values"][".:held_ticks"] = 0
                    if options.persistent:
                        if fault == "split":
                            results[1]["probes"][-1]["values"][".:player_pid"] += 1
                        if fault == "leak":
                            results[1]["probes"][1]["values"][".:held_ticks"] = 1
                        if fault == "index":
                            results[1]["batch_index"] = 0
                        if fault == "size":
                            results[1]["batch_size"] = 1
                        if fault == "metadata":
                            results[1]["warnings"] = ["unexpected"]
                    return results
                rah_run.preflight(options.project, plans)
                self.assertEqual(len(plans), 2)
                self.assertEqual(plans[0], plans[1])
                sample = dict(client.last, ok=True, catalog={
                    "actions": ["move_left", "move_right"], "paths": ["Player:speed", "Player:position:x"],
                    "scripts": {"Player": "res://scripts/player.gd"}})
                return sample, dict(sample, ok=fault != "offline-repeat")
            def start(cfg, project, *unused):
                shutil.copytree(project, workspace, dirs_exist_ok=True)
                return client
            with patch.object(gates, "start_client", side_effect=start), \
                 patch.object(gates, "initialize"), \
                 patch.object(gates, "playtest_job_pids", return_value={1, 2}), \
                 patch.object(gates, "playtest_instances"), \
                 patch("rah_run.execute", side_effect=offline), \
                 patch.object(gates, "playtest_exchange", side_effect=exchange), \
                 patch("gates.audio_exit.check_audio_exit", return_value=["audio retained"] if fault == "audio-exit" else []) as audio, \
                 patch.object(gates, "record", side_effect=lambda *r: reports.append(r)):
                cfg = SimpleNamespace(work=root)
                gates.gate_playtest(cfg, root)
                audio.assert_called_once_with(cfg, root)
            if fault is None:
                self.assertEqual(batches, [(60, False), (60, True), (30, False), (30, True)])
            self.assertTrue(client.closed)
            self.assertEqual(len(reports), 1)
            self.assertNotIn("private diagnostic", reports[0][2])
            return reports[0], calls

    def test_complete_scenario_set(self):
        report, calls = self.run_gate()
        self.assertTrue(report[1], report)
        self.assertEqual(len(calls), 32)
        self.assertEqual([a["log_limit_bytes"] for a, _ in calls if "log_limit_bytes" in a], [1, 3145729])
        self.assertEqual(calls[0], calls[2])
        self.assertEqual(calls[1], calls[3])
        self.assertIn("queued-run", [control for _, control in calls])
        self.assertIn("game_stop", [control for _, control in calls])
        self.assertEqual(calls[-7], calls[-5])
        self.assertEqual(calls[-6], calls[-4])
        self.assertEqual(calls[-7][0]["fps"], 100)
        self.assertEqual(sum(any("call" in e for e in a.get("timeline", [])) for a, _ in calls), 4)
        self.assertEqual(calls[5][0]["duration"], 5)
        self.assertNotIn("timeline", calls[5][0])

    def test_scenario_failures_and_cleanup(self):
        for fault in ("offline-repeat", "annotation", "exception", "refusal", "error-stack", "error-count", "error-counter",
                      "repeat", "repeat30", "reused-run", "normal-exit", "warnings", "workspace", "shutdown", "close",
                      "queued-run", "stop-ack", "stop-race", "physics-rate", "game-calls", "game-tools", "log-budget", "audio-exit"):
            with self.subTest(fault=fault):
                report, _ = self.run_gate(fault)
                self.assertFalse(report[1], report)

    def test_persistent_requires_one_process_and_exact_replays(self):
        for fault in ("fallback", "split", "index", "size", "leak", "metadata", "no-input", "static"):
            with self.subTest(fault=fault):
                report, _ = self.run_gate(fault)
                self.assertFalse(report[1], report)
                self.assertIn("persistent", report[2])


class ShutdownTests(unittest.TestCase):
    def test_control_requires_the_actual_exit_diagnostics(self):
        lines = ["WARNING: ObjectDB instances leaked at exit", "   at: ObjectDB::cleanup",
                 "ERROR: 1 resources still in use at exit"]
        retained = dict(data(), log=lines, log_bytes=100)
        audio_exit_orphan(retained)
        with self.assertRaises(gates.PlaytestFailure):
            audio_exit_clean(retained, "active")
        for change in ({"log": []}, {"log": lines[:1]}, {"log": lines + ["WARNING: unrelated"]},
                       {"log": ["WARNING: unrelated", lines[-1]]},
                       {"log": [lines[0], "ERROR: 11 resources still in use at exit"]},
                       {"truncated": True}, {"ended_by": "timeout"}):
            with self.subTest(change=change), self.assertRaises(gates.PlaytestFailure):
                audio_exit_orphan(dict(retained, **change))

    def test_exit_log_is_required_even_when_the_debugger_reported_no_errors(self):
        clean = dict(data(), log=["Ready"], log_bytes=6)
        audio_exit_clean(clean, "clean")
        for change in ({"log": ["WARNING: ObjectDB instances leaked at exit"]},
                       {"log": ["ERROR: 1 resources still in use at exit"]},
                       {"log": ["WARNING: unrelated fixture diagnostic"]},
                       {"log": "debugger output"}, {"log": []}, {"log_bytes": 0}, {"truncated": True},
                       {"encoder_truncated": True}, {"exit_code": 1}, {"warnings": ["warning"]},
                       {"errors": ["error"]}):
            with self.subTest(change=change), self.assertRaises(gates.PlaytestFailure):
                audio_exit_clean(dict(clean, **change), "check")

    def test_shutdown_write_is_detected_even_after_early_failure(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            workspace = gates.fresh_fixture(root, "workspace", "playtest")
            client = SimpleNamespace(proc=SimpleNamespace(pid=1))
            def request(method, params=None, **kwargs):
                if method == "tools/list":
                    return {"result": {"tools": [{"name": n, "annotations": {"readOnlyHint": True,
                        "openWorldHint": False}} for n in ("game_run", "game_stop", "host_info", "debug_mark", "debug_read")]}}
                return success({"ready": True, "pid": 2, "project": {"path": str(workspace)}})
            def close():
                (workspace / "shutdown.txt").write_text("changed")
                return 0
            client.request, client.close = request, close
            records = []
            def start(cfg, project, *unused):
                shutil.copytree(project, workspace, dirs_exist_ok=True)
                return client
            with patch.object(gates, "start_client", side_effect=start), \
                 patch.object(gates, "initialize"), \
                 patch.object(gates, "playtest_job_pids", return_value={1, 2}), \
                 patch.object(gates, "playtest_instances"), \
                 patch.object(gates, "playtest_exchange", side_effect=gates.PlaytestFailure("test stop")), \
                 patch("gates.audio_exit.check_audio_exit", return_value=[]), \
                 patch.object(gates, "record", side_effect=lambda *r: records.append(r)):
                gates.gate_playtest(None, root)
            self.assertIn("shutdown changed workspace", records[0][2])
            self.assertFalse(records[0][1])


if __name__ == "__main__":
    unittest.main()
