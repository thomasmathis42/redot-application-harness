"""Check benchmark timing with fixed clocks, plus one pass through real processes."""
import contextlib
import io
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

BENCHMARKS = Path(__file__).resolve().parents[1] / "benchmarks"
sys.path.insert(0, str(BENCHMARKS))
import timing

S = timing.SECOND
MONO, WALL = 7_000 * S + 123, 1_700_000_000 * S + 456
# Dispatch, a slow start, two runner calls and a report at 400 seconds.
TRIAL = (("dispatch", 0), ("ready", 60), ("first_test_request", 100), ("runner_start", 101), ("runner_end", 131),
         ("first_finding", 140), ("diagnosis", 200), ("runner_start", 210), ("runner_end", 260),
         ("submission", 300), ("report", 400))


def clocks(seconds, drift=0):
    return {"mono_ns": MONO + seconds * S, "wall_ns": WALL + (seconds + drift) * S}


def log(events, deadline=480):
    entries = [{"event": name, **clocks(seconds)} for name, seconds in events]
    if deadline:
        entries[0]["deadline_ns"] = deadline * S
    return encode(entries)


def encode(entries):
    return b"".join(json.dumps(entry).encode() + b"\n" for entry in entries)


def without(*names):
    return [event for event in TRIAL if event[0] not in names]


class SummaryTests(unittest.TestCase):
    def assert_invalid(self, data, problem):
        result = timing.summarize(data)
        self.assertEqual(result["status"], "invalid")
        self.assertFalse(result["comparable"])
        self.assertIn(problem, result["problems"])
        self.assertEqual(result["deadline"], {"submission": "unknown", "report": "unknown"})
        for key in ("end_to_end_ns", "startup_ns", "pre_request_ns", "agent_active_ns", "runner_total_ns",
                    "nonrunner_ns"):
            self.assertIsNone(result[key], key)

    def test_complete_trial(self):
        self.assertEqual(timing.summarize(log(TRIAL)), {
            "status": "complete", "comparable": True, "problems": [], "deadline_ns": 480 * S,
            "deadline": {"submission": "met", "report": "met"},
            "elapsed_ns": {"dispatch": 0, "ready": 60 * S, "first_test_request": 100 * S, "first_finding": 140 * S,
                           "diagnosis": 200 * S, "submission": 300 * S, "report": 400 * S, "interrupted": None},
            "runner_intervals": [{"start_ns": 101 * S, "end_ns": 131 * S}, {"start_ns": 210 * S, "end_ns": 260 * S}],
            "end_to_end_ns": 400 * S, "startup_ns": 60 * S, "pre_request_ns": 100 * S, "agent_active_ns": 340 * S,
            "runner_total_ns": 80 * S, "nonrunner_ns": 260 * S})

    def test_deadline_counts_from_dispatch_despite_a_late_ready(self):
        # 18 minutes pass before the first request in an 8 minute challenge.
        late = [(name, seconds + 1080 if seconds else 0) for name, seconds in TRIAL]
        result = timing.summarize(log(late))
        self.assertLess(result["agent_active_ns"], result["deadline_ns"])
        self.assertEqual(result["deadline"], {"submission": "missed", "report": "missed"})
        self.assertTrue(result["comparable"])

    def test_deadline_boundary_and_separate_submission(self):
        for limit, submission, report in ((300, "met", "missed"), (299, "missed", "missed"), (400, "met", "met"),
                                          (None, "none", "none")):
            with self.subTest(limit=limit):
                self.assertEqual(timing.summarize(log(TRIAL, limit))["deadline"],
                                 {"submission": submission, "report": report})

    def test_absent_results_stay_comparable(self):
        result = timing.summarize(log([("dispatch", 0), ("ready", 5), ("report", 50)]))
        self.assertTrue(result["comparable"])
        self.assertIsNone(result["pre_request_ns"])
        self.assertIsNone(result["elapsed_ns"]["first_finding"])
        self.assertEqual(result["runner_total_ns"], 0)
        self.assertEqual(result["nonrunner_ns"], 45 * S)
        self.assertEqual(result["deadline"], {"submission": "not_submitted", "report": "met"})

    def test_finding_may_precede_the_first_request(self):
        self.assertTrue(timing.summarize(log([
            ("dispatch", 0), ("ready", 5), ("first_finding", 6), ("first_test_request", 7), ("report", 8),
        ]))["comparable"])

    def test_missing_events_are_incomplete(self):
        result = timing.summarize(log(without("ready")))
        self.assertEqual(result["status"], "incomplete")
        self.assertEqual(result["end_to_end_ns"], 400 * S)
        self.assertIsNone(result["agent_active_ns"])
        self.assertIsNone(result["nonrunner_ns"])

        result = timing.summarize(log(without("report")))
        self.assertEqual(result["status"], "incomplete")
        self.assertIsNone(result["end_to_end_ns"])
        self.assertEqual(result["deadline"], {"submission": "met", "report": "unknown"})

        result = timing.summarize(log(TRIAL[:8] + TRIAL[9:]))
        self.assertEqual(result["status"], "incomplete")
        self.assertIsNone(result["runner_total_ns"])
        self.assertIsNone(result["nonrunner_ns"])

    def test_interrupted_during_a_runner_call(self):
        for seconds, state in ((470, "unknown"), (481, "missed")):
            with self.subTest(seconds=seconds):
                result = timing.summarize(log(TRIAL[:4] + (("interrupted", seconds),)))
                self.assertEqual(result["status"], "interrupted")
                self.assertFalse(result["comparable"])
                self.assertEqual(result["pre_request_ns"], 100 * S)
                self.assertIsNone(result["end_to_end_ns"])
                self.assertIsNone(result["runner_total_ns"])
                self.assertEqual(result["deadline"], {"submission": state, "report": state})

    def test_disordered_events(self):
        for events, problem in (
            ([("dispatch", 0), ("first_test_request", 1), ("ready", 2), ("report", 3)],
             "first_test_request precedes ready"),
            ([("dispatch", 0), ("ready", 1), ("diagnosis", 2), ("first_finding", 3), ("report", 4)],
             "diagnosis precedes first_finding"),
            ([("dispatch", 0), ("ready", 1), ("runner_start", 2), ("runner_end", 3), ("first_test_request", 4),
              ("report", 5)], "runner_start precedes first_test_request"),
            (without("first_test_request"), "runner_start without first_test_request"),
            (TRIAL[:4] + TRIAL[3:], "runner_start while a runner was open"),
            (TRIAL[:3] + TRIAL[4:], "runner_end without runner_start"),
            (TRIAL[:2] + TRIAL[1:], "ready is recorded twice"),
            (TRIAL + (("runner_start", 401),), "runner_start follows report"),
            (TRIAL + (("interrupted", 401),), "interrupted follows report"),
            (TRIAL[1:], "the first event is not dispatch"),
        ):
            with self.subTest(problem=problem):
                self.assert_invalid(log(events), problem)

    def test_unreliable_clocks(self):
        def trial(last):
            return encode([{"event": "dispatch", **clocks(0)}, {"event": "ready", **clocks(10)},
                           {"event": "report", **last}])
        self.assert_invalid(trial(clocks(9)), "the monotonic clock went backwards at report")
        self.assert_invalid(trial(clocks(20, drift=6)), "the clocks disagree at report")
        self.assert_invalid(trial(clocks(20, drift=-6)), "the clocks disagree at report")
        self.assertTrue(timing.summarize(trial(clocks(20, drift=5)))["comparable"])

    def test_malformed_logs(self):
        good = log(TRIAL)
        number = len(TRIAL) + 1
        for bad in (b'{"event": "rep', b"\xff", b"[]", b"3", b"{}", b'{"event": "secret", "mono_ns": 1, "wall_ns": 1}',
                    b'{"event": "ready", "mono_ns": 1.5, "wall_ns": 1}',
                    b'{"event": "ready", "mono_ns": 1, "wall_ns": true}',
                    b'{"event": "dispatch", "mono_ns": 1, "wall_ns": 1, "deadline_ns": "8"}'):
            with self.subTest(bad=bad):
                self.assert_invalid(good + bad, f"line {number} is malformed")
                self.assertNotIn("secret", json.dumps(timing.summarize(good + bad)))
        self.assert_invalid(b"", "the first event is not dispatch")


class CommandTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def call(self, *args, seconds=0):
        out, err = io.StringIO(), io.StringIO()
        with (patch.object(timing, "read_clocks", return_value=clocks(seconds)), contextlib.redirect_stdout(out),
              contextlib.redirect_stderr(err)):
            try:
                code = timing.main([str(arg) for arg in args])
            except SystemExit as stopped:
                code = stopped.code
        return code, out.getvalue(), err.getvalue()

    def test_commands_write_only_names_clocks_and_deadline(self):
        path = self.root / "a.jsonl"
        self.assertEqual(self.call("start", path, "--deadline-seconds", 480), (0, "", ""))
        for event, seconds in TRIAL[1:]:
            self.assertEqual(self.call("mark", path, event, seconds=seconds), (0, "", ""))
        self.assertEqual(path.read_bytes(), log(TRIAL))
        code, out, _ = self.call("report", path)
        self.assertEqual(code, 0)
        self.assertEqual(json.loads(out)["trials"], [{"trial": "a", **timing.summarize(log(TRIAL))}])
        self.assertNotIn(self.root.name, out)

    def test_folder_report_keeps_every_trial(self):
        slow = [(name, seconds * 2) for name, seconds in TRIAL]
        for name, data in (("d", b""), ("c", log(TRIAL[:3] + (("interrupted", 500),))), ("b", log(TRIAL[:3])),
                           ("a", log(slow))):
            (self.root / f"{name}.jsonl").write_bytes(data)
        code, out, _ = self.call("report", self.root)
        result = json.loads(out)
        self.assertEqual(code, 1)
        self.assertEqual([(trial["trial"], trial["status"]) for trial in result["trials"]],
                         [("a", "complete"), ("b", "incomplete"), ("c", "interrupted"), ("d", "invalid")])
        self.assertEqual(result["counts"], {"trials": 4, "complete": 1, "incomplete": 1, "interrupted": 1,
                                            "invalid": 1, "deadline_missed": 2})

    def test_errors_change_nothing_and_hide_paths(self):
        path = self.root / "a.jsonl"
        self.assertEqual(self.call("mark", path, "ready"), (2, "", "timing: FileNotFoundError\n"))
        self.assertEqual(self.call("report", self.root), (2, "", "timing: FileNotFoundError\n"))
        self.assertEqual(self.call("start", self.root / "a.txt")[0], 2)
        for deadline in ("0", "-1", "1.5"):
            self.assertEqual(self.call("start", path, "--deadline-seconds", deadline)[0], 2)
        self.assertEqual(list(self.root.iterdir()), [])
        self.assertEqual(self.call("start", path)[0], 0)
        before = path.read_bytes()
        self.assertEqual(self.call("start", path, seconds=9), (2, "", "timing: FileExistsError\n"))
        self.assertEqual(self.call("mark", path, "dispatch")[0], 2)
        self.assertEqual(self.call("mark", path, "note")[0], 2)
        self.assertEqual(path.read_bytes(), before)

    def test_timed_runner_preserves_failure_without_logging_args(self):
        path = self.root / "wrapped.jsonl"
        path.write_bytes(log(TRIAL[:3]))
        code, _, _ = self.call("run", path, "--", sys.executable, "-B", "-c", "raise SystemExit(7)", seconds=101)
        self.assertEqual(code, 7)
        self.assertNotIn(b"SystemExit", path.read_bytes())
        self.call("mark", path, "report", seconds=105)
        result = timing.summarize(path.read_bytes())
        self.assertEqual(result["status"], "complete")
        self.assertEqual(len(result["runner_intervals"]), 1)

    def test_monotonic_time_spans_separate_processes(self):
        path = self.root / "real.jsonl"
        for args in (("start", path), ("mark", path, "ready"), ("mark", path, "report"), ("report", path)):
            done = subprocess.run([sys.executable, "-B", str(BENCHMARKS / "timing.py"), *map(str, args)],
                                  capture_output=True, text=True, timeout=30)
            self.assertEqual((done.returncode, done.stderr), (0, ""))
        trial, = json.loads(done.stdout)["trials"]
        self.assertGreater(trial["agent_active_ns"], 0)
        self.assertEqual(trial["end_to_end_ns"], trial["startup_ns"] + trial["agent_active_ns"])


if __name__ == "__main__":
    unittest.main()
