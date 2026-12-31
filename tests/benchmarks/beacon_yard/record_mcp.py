"""Record one private benchmark connection without interpreting its MCP messages.

Run python -B record_mcp.py <private-directory> -- <launcher> <args...>.
Each line is recorded before forwarding. A matching reply proves the launcher
answered. It cannot prove the client read the reply. Treat a missing or invalid
exit record as an incomplete connection. The caller owns the process tree.
"""

import hashlib
import json
import os
import subprocess
import sys
import tempfile
import threading
from datetime import datetime, timezone
from pathlib import Path


def run(root, command):
    prefix = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ-")
    folder = Path(tempfile.mkdtemp(prefix=prefix, dir=root))
    index = (folder / "index.jsonl").open("x", encoding="ascii", newline="\n")
    child = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    lock = threading.Lock()
    disconnected = threading.Event()
    count = 0
    finished = False

    def stop(message):
        # A capture failure must leave an incomplete session and no success marker.
        try:
            if child.poll() is None:
                child.kill()
            os.write(2, b"record_mcp: " + message + b"\n")
        finally:
            os._exit(1)

    def record(direction, line):
        nonlocal count
        with lock:
            if finished:
                return False
            count += 1
            with (folder / f"{count:06d}-{direction}.json").open("xb") as stream:
                stream.write(line)
            entry = dict(n=count, direction=direction, utc=datetime.now(timezone.utc).isoformat(),
                         bytes=len(line), sha256=hashlib.sha256(line).hexdigest())
            index.write(json.dumps(entry) + "\n")
            index.flush()
            return True

    def relay(direction, source, target):
        try:
            for line in source:
                if not record(direction, line):
                    return
                if target is None:
                    continue
                try:
                    target.write(line)
                    target.flush()
                except OSError:
                    # A closed Windows pipe can also report EINVAL. Only catch
                    # forwarding errors here, never a failed recording write.
                    disconnected.set()
                    if direction == "in":
                        return
                    # The client closed its read end. Retain any remaining replies.
                    target = None
            if direction == "in":
                child.stdin.close()
        except Exception:
            # A failed relay thread must never look like an orderly EOF.
            stop(b"stream or recording error")

    # A server may exit before the client closes stdin. Do not wait for a
    # new client line to notice that the connection has ended.
    incoming = threading.Thread(target=relay, args=("in", sys.stdin.buffer, child.stdin), daemon=True)
    outgoing = threading.Thread(target=relay, args=("out", child.stdout, sys.stdout.buffer), daemon=True)
    incoming.start()
    outgoing.start()
    try:
        code = child.wait()
        outgoing.join(timeout=10)
        if outgoing.is_alive():
            stop(b"launcher exited with an open output pipe")
        if disconnected.is_set():
            stop(b"pipe closed while forwarding")
        with lock:
            finished = True
            index.close()
            with (folder / "exit.json").open("x", encoding="ascii") as stream:
                json.dump(dict(code=code, count=count), stream)
        if sys.platform == "win32" and code >= 1 << 31:
            # Popen reports a DWORD. os._exit takes a signed C int.
            return code - (1 << 32)
        return code if code >= 0 else 128 - code
    except KeyboardInterrupt:
        stop(b"interrupted")


def main(argv):
    if len(argv) < 4 or argv[2] != "--" or not Path(argv[1]).is_dir():
        print("usage: record_mcp.py <private-directory> -- <launcher> <args...>", file=sys.stderr, flush=True)
        return 2
    try:
        return run(argv[1], argv[3:])
    except OSError as error:
        print(f"record_mcp: {type(error).__name__}", file=sys.stderr, flush=True)
        return 1


if __name__ == "__main__":
    # The daemon may still hold the buffered stdin lock. All writes above
    # have been flushed, so skip interpreter cleanup of the standard streams.
    os._exit(main(sys.argv))
