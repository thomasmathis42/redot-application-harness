"""Exercise the benchmark recorder through a disposable stdio launcher."""
import hashlib
import json
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest
from datetime import datetime
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
RECORDER = REPO / "tests" / "benchmarks" / "beacon_yard" / "record_mcp.py"
TIMEOUT = 20

FAKE = textwrap.dedent(r'''
    import json, sys
    mode, code = sys.argv[1], int(sys.argv[2])
    print("fake diagnostic", file=sys.stderr, flush=True)
    for raw in sys.stdin.buffer:
        if mode == "echo":
            sys.stdout.buffer.write(raw)
            sys.stdout.buffer.flush()
            continue
        msg = json.loads(raw)
        if "id" not in msg:
            continue
        if msg.get("method") == "fail":
            reply = {"jsonrpc": "2.0", "id": msg["id"], "error": {"code": -32601, "message": "no"}}
        else:
            reply = {"jsonrpc": "2.0", "id": msg["id"], "result": {"ok": msg.get("method")}}
        sys.stdout.buffer.write((json.dumps(reply) + "\n").encode())
        sys.stdout.buffer.flush()
        if mode == "early":
            sys.exit(code)
    sys.exit(code)
''')


def line(obj):
    return (json.dumps(obj) + "\n").encode()


class BenchmarkTransportTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.logs = self.root / "logs"
        self.logs.mkdir()
        self.fake = self.root / "fake_launcher.py"
        self.fake.write_text(FAKE, encoding="utf-8")

    def command(self, mode="reply", code=0):
        return [sys.executable, "-B", str(RECORDER), str(self.logs), "--", sys.executable, "-B", str(self.fake),
                mode, str(code)]

    def run_recorder(self, payload, mode="reply", code=0):
        before = set(self.logs.iterdir())
        proc = subprocess.run(self.command(mode, code), input=payload, capture_output=True, timeout=TIMEOUT)
        self.assertEqual(proc.returncode, code, proc.stderr)
        new = set(self.logs.iterdir()) - before
        self.assertEqual(len(new), 1, "each call must create exactly one new log directory")
        return proc, new.pop()

    def entries(self, folder, interrupted=False):
        rows = [json.loads(r) for r in (folder / "index.jsonl").read_text(encoding="utf-8").splitlines() if r]
        expected = {"index.jsonl"} if interrupted else {"index.jsonl", "exit.json"}
        for i, row in enumerate(rows, 1):
            self.assertEqual(row["n"], i)
            name = folder / f"{i:06d}-{row['direction']}.json"
            expected.add(name.name)
            data = name.read_bytes()
            self.assertEqual(row["bytes"], len(data))
            self.assertEqual(row["sha256"], hashlib.sha256(data).hexdigest())
            stamp = datetime.fromisoformat(row["utc"].replace("Z", "+00:00"))
            self.assertIsNotNone(stamp.utcoffset())
            self.assertEqual(stamp.utcoffset().total_seconds(), 0)
        self.assertEqual({p.name for p in folder.iterdir()}, expected)
        if interrupted:
            self.assertFalse((folder / "exit.json").exists())
            return rows, None
        exit_info = json.loads((folder / "exit.json").read_text(encoding="utf-8"))
        self.assertEqual(exit_info["count"], len(rows))
        return rows, exit_info

    def frames(self, folder, rows):
        return [(r["direction"], (folder / f"{r['n']:06d}-{r['direction']}.json").read_bytes()) for r in rows]

    def test_initialize_id_reuse_on_two_connections_never_overwrites(self):
        init = line({"jsonrpc": "2.0", "id": 1, "method": "initialize"})
        _, first = self.run_recorder(init)
        snapshot = {p.name: p.read_bytes() for p in first.iterdir()}
        _, second = self.run_recorder(init + line({"jsonrpc": "2.0", "id": 2, "method": "tools/list"}))
        self.assertNotEqual(first, second)
        self.assertEqual({p.name: p.read_bytes() for p in first.iterdir()}, snapshot)
        self.assertEqual(len(self.entries(first)[0]), 2)
        self.assertEqual(len(self.entries(second)[0]), 4)

    def test_calls_notifications_and_failed_replies_are_kept_apart(self):
        payload = (line({"jsonrpc": "2.0", "id": 1, "method": "initialize"})
                   + line({"jsonrpc": "2.0", "method": "notifications/initialized"})
                   + line({"jsonrpc": "2.0", "id": 2, "method": "fail"})
                   + line({"jsonrpc": "2.0", "id": 3, "method": "tools/call"}))
        proc, folder = self.run_recorder(payload)
        rows, _ = self.entries(folder)
        frames = self.frames(folder, rows)
        self.assertEqual([d for d, _ in frames].count("in"), 4)
        outs = [json.loads(b) for d, b in frames if d == "out"]
        self.assertEqual([o["id"] for o in outs], [1, 2, 3])
        self.assertIn("error", outs[1])
        self.assertNotIn("result", outs[1])
        notification = [json.loads(b) for d, b in frames if d == "in"][1]
        self.assertNotIn("id", notification)
        self.assertEqual(proc.stdout, b"".join(b for d, b in frames if d == "out"))

    def test_utf8_whitespace_and_crlf_are_byte_exact(self):
        odd = ['{ "jsonrpc" :\t"2.0", "id":7 ,"method":"caf\u00e9 \u2603"}\r\n'.encode("utf-8"),
               '{"jsonrpc":"2.0","method":"n\u00f8te"}   \n'.encode("utf-8")]
        proc, folder = self.run_recorder(b"".join(odd), mode="echo")
        rows, _ = self.entries(folder)
        frames = self.frames(folder, rows)
        self.assertEqual([b for d, b in frames if d == "in"], odd)
        self.assertEqual([b for d, b in frames if d == "out"], odd)
        self.assertEqual(proc.stdout, b"".join(odd))

    def test_large_lines_and_unterminated_tail(self):
        lines = [b'{"data":"' + b'x' * (4 * 1024 * 1024) + b'"}\n', b'\n', b'partial']
        proc, folder = self.run_recorder(b"".join(lines), mode="echo")
        frames = self.frames(folder, self.entries(folder)[0])
        for direction in ("in", "out"):
            self.assertEqual([b for d, b in frames if d == direction], lines)
        self.assertEqual(proc.stdout, b"".join(lines))

    def test_restart_after_interruption_keeps_the_first_handshake(self):
        init = line({"jsonrpc": "2.0", "id": 1, "method": "initialize"})
        proc = subprocess.Popen(self.command(), stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            proc.stdin.write(init)
            proc.stdin.flush()
            deadline = time.monotonic() + TIMEOUT
            while time.monotonic() < deadline and proc.poll() is None:
                if any(p.read_bytes().count(b"\n") >= 2 for p in self.logs.glob("*/index.jsonl")):
                    break
                time.sleep(0.05)
            else:
                self.fail("initialization was not recorded while connected")
        finally:
            proc.kill()
            proc.communicate(timeout=TIMEOUT)
        (partial,) = self.logs.iterdir()
        rows, _ = self.entries(partial, interrupted=True)
        self.assertEqual([r["direction"] for r in rows], ["in", "out"])
        self.assertEqual((partial / "000001-in.json").read_bytes(), init)
        self.assertEqual(json.loads((partial / "000002-out.json").read_bytes())["result"], {"ok": "initialize"})
        snapshot = {p.name: p.read_bytes() for p in partial.iterdir()}
        _, folder = self.run_recorder(init)
        self.assertNotEqual(folder, partial)
        self.assertEqual({p.name: p.read_bytes() for p in partial.iterdir()}, snapshot)
        self.entries(folder)

    def test_exit_status_and_stderr_stay_separate(self):
        proc, folder = self.run_recorder(line({"jsonrpc": "2.0", "id": 1, "method": "ping"}), code=5)
        rows, exit_info = self.entries(folder)
        self.assertEqual(exit_info["code"], 5)
        self.assertEqual(proc.returncode, 5)
        self.assertNotIn(b"fake diagnostic", proc.stdout)
        self.assertIn(b"fake diagnostic", proc.stderr)
        for _, data in self.frames(folder, rows):
            self.assertNotIn(b"fake diagnostic", data)

    @unittest.skipUnless(sys.platform == "win32", "Windows process exit codes are unsigned")
    def test_high_bit_exit_code_is_preserved(self):
        proc = subprocess.run(self.command(code=-42), input=b"", capture_output=True, timeout=TIMEOUT)
        (folder,) = self.logs.iterdir()
        rows, exit_info = self.entries(folder)
        self.assertEqual(rows, [])
        self.assertEqual(proc.returncode, (1 << 32) - 42, proc.stderr)
        self.assertEqual(exit_info["code"], proc.returncode)

    def test_disconnected_reader_keeps_remaining_replies_without_marking_success(self):
        messages = [line({"id": i, "method": "ping"}) for i in range(1, 4)]
        with subprocess.Popen(self.command(), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE) as proc:
            try:
                proc.stdout.close()
                proc.stdin.write(b"".join(messages))
                proc.stdin.close()
                self.assertEqual(proc.wait(timeout=TIMEOUT), 1)
            finally:
                if proc.poll() is None:
                    proc.kill()
        (folder,) = self.logs.iterdir()
        rows, _ = self.entries(folder, interrupted=True)
        frames = self.frames(folder, rows)
        self.assertEqual([b for d, b in frames if d == "in"], messages)
        self.assertEqual([json.loads(b)["id"] for d, b in frames if d == "out"], [1, 2, 3])

    def test_early_server_exit_with_client_input_open_is_bounded(self):
        proc = subprocess.Popen(self.command("early", 3), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE)
        try:
            proc.stdin.write(line({"jsonrpc": "2.0", "id": 1, "method": "initialize"}))
            proc.stdin.flush()  # stdin is deliberately left open.
            self.assertEqual(proc.wait(timeout=TIMEOUT), 3)
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.communicate(timeout=TIMEOUT)
        (folder,) = list(self.logs.iterdir())
        rows, exit_info = self.entries(folder)
        self.assertEqual(exit_info["code"], 3)
        self.assertEqual([r["direction"] for r in rows], ["in", "out"])


if __name__ == "__main__":
    unittest.main()
