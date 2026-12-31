"""Exercise the optional update channel with disposable releases and MCP streams."""

import io
import json
from pathlib import Path
import queue
import subprocess
import sys
import time
from types import SimpleNamespace

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_channel as channel
import rah_package as package


def payload(root, version):
    (root / "tools").mkdir(parents=True, exist_ok=True)
    (root / "example").mkdir(exist_ok=True)
    (root / "tools/rah_channel.py").write_bytes(b"# example")
    (root / "example/project.godot").write_text(version)
    (root / channel.EDITOR).write_text(version)
    (root / "rah.exe").write_bytes(b"launcher")
    files = channel.inventory(root)
    (root / "build.json").write_text(json.dumps({
        "editor": {channel.EDITOR: files[channel.EDITOR]}, "launcher": {"rah.exe": files["rah.exe"]}}))
    return channel.inventory(root)


def test_channel_pins_payload_and_keeps_original_project(tmp_path):
    src, dest = tmp_path / "src", tmp_path / "dest"
    first = package.publish_channel(src, payload(src, "a"), dest)
    second = package.publish_channel(src, payload(src, "b"), dest)
    assert package.publish_channel(src, channel.inventory(src), dest) == second
    assert json.loads((dest / "channel.json").read_bytes()) == {"current": second, "previous": first}
    assert (dest / "example/project.godot").read_text() == "a"
    folder, _ = channel.release(dest, second)
    (folder / "tools/rah_channel.py").write_text("changed")
    with pytest.raises(channel.Rejected):
        channel.release(dest, second)
    assert channel.release(dest, first)[0].is_dir()


def test_drift_between_smoke_and_publish_does_not_advance_pointer(tmp_path):
    src, dest = tmp_path / "src", tmp_path / "dest"
    key = package.publish_channel(src, payload(src, "a"), dest)
    files = payload(src, "b")
    (src / "extra.dll").write_bytes(b"extra")
    with pytest.raises(RuntimeError, match="changed after verification"):
        package.publish_channel(src, files, dest)
    assert json.loads((dest / "channel.json").read_bytes())["current"] == key


@pytest.mark.parametrize("value", ["../bad", "a" * 65, "z" * 64, "", None])
def test_invalid_release_id(tmp_path, value):
    with pytest.raises(channel.Rejected):
        channel.release(tmp_path, value)


@pytest.mark.parametrize("enabled", [False, True])
def test_start_checks_registered_and_visible_tools_separately(monkeypatch, enabled):
    marker = dict(module="build", tag="stable", patch_series="patches")
    core = ["host_info", "game_run", "project_switch", "project_package", "guide"]
    group = dict(tools=["extra"], enabled=enabled)
    info = dict(ready=True, build_id="build", redot={"tag": "stable"}, patch_series="patches",
                projects=["initial"], tool_count=len(core) + 1, addons=[group], notices=[{"kind": "manifest_missing"}])
    visible = core + (["extra"] if enabled else [])

    class Child:
        def request(self, method, params, deadline):
            assert method == "initialize"
            return dict(serverInfo={"name": "rah"}, capabilities={"tools": {"listChanged": True}})

        def requests(self, calls, deadline):
            assert calls == (("tools/call", {"name": "host_info", "arguments": {}}), ("tools/list", {}))
            return [{"structuredContent": info},
                    {"tools": [dict(name=name, inputSchema={"type": "object"}) for name in visible]}]

        def send(self, line):
            pass

        def close(self):
            pass

    monkeypatch.setattr(channel, "Backend", lambda folder, args: Child())
    child, _ = channel.start((None, marker), [], {})
    assert child.startup_notices == info["notices"]
    # Replacing the editor on a live connection must not repeat a cold-start reminder.
    info.update(session="session", project_alias="initial", project={}, mode="data", denied=[])
    group.update(id="a", adapters={"ops": [dict(op="press", route="button", tool="extra", state="hung",
                                               diff={"reason": "interrupted_call"})]})
    assert len(channel.start((None, marker), [], {})[0].startup_notices) == 2
    replacement, _ = channel.start((None, marker), [], {}, previous=info)
    assert replacement.startup_notices == info["notices"]
    for wrong in (visible[:-1], visible + ["guide"], core[:-1] + ["extra"], core + ["other"]):
        visible = wrong
        with pytest.raises(channel.Rejected, match="invalid catalog"):
            channel.start((None, marker), [], {})


@pytest.mark.parametrize(("reversed_order", "upgrade"), [(False, False), (True, False), (True, True)])
def test_start_pipelines_startup_probes_and_routes_by_id(monkeypatch, reversed_order, upgrade):
    marker = dict(module="build", tag="stable", patch_series="patches")
    core = ["host_info", "game_run", "project_switch", "project_package"]
    button = dict(op="press", route="button", tool="a_press", state="hung", diff={"reason": "interrupted_call"})
    info = dict(ready=True, build_id="build", redot={"tag": "stable"}, patch_series="patches",
                session="sess", project_alias="initial", projects=["initial"], project={"name": "demo"},
                mode="data", denied=[], tool_count=len(core) + 1,
                addons=[dict(id="a", enabled=False, tools=["a_press"], adapters={"ops": [button]})],
                notices=[{"kind": "manifest_missing"}])
    tools = [dict(name=name, inputSchema={"type": "object"}) for name in core]
    incoming, output, sent = queue.Queue(), [], []

    def on_send(msg):
        sent.append(msg)
        if msg.get("method") == "initialize":
            incoming.put(channel.encode({
                "jsonrpc": "2.0", "id": msg["id"],
                "result": {"serverInfo": {"name": "rah"}, "capabilities": {"tools": {"listChanged": True}}},
            }))
        elif msg.get("method") == "tools/list":
            # Both probes must already be in flight before either reply is delivered.
            assert [m.get("method") for m in sent] == ["initialize", "notifications/initialized", "tools/call", "tools/list"]
            host_id, list_id = sent[2]["id"], msg["id"]
            assert host_id != list_id
            # Unrelated responses and server requests reusing a probe ID must stay isolated.
            incoming.put(channel.encode({"jsonrpc": "2.0", "id": "other", "result": {"structuredContent": {}}}))
            incoming.put(channel.encode({"jsonrpc": "2.0", "id": host_id, "method": "ping"}))
            replies = [
                {"jsonrpc": "2.0", "id": host_id,
                 "result": {"structuredContent": info, "_meta": {"rah/late_log": [{"text": "startup"}]}}},
                {"jsonrpc": "2.0", "id": list_id,
                 "result": {"tools": tools, "_meta": {"rah/late_log": [{"text": "ignored"}]}}},
            ]
            for reply in (reversed(replies) if reversed_order else replies):
                incoming.put(channel.encode(reply))

    class Stdin:
        def write(self, line):
            on_send(json.loads(line))

        def flush(self):
            pass

        def close(self):
            incoming.put(None)

    process = SimpleNamespace(stdin=Stdin(), stdout=io.BytesIO(), returncode=0, wait=lambda timeout=None: 0)
    monkeypatch.setattr(channel.subprocess, "Popen", lambda *a, **kw: process)
    monkeypatch.setattr(channel, "lines", lambda stream: iter(incoming.get, None))
    monkeypatch.setattr(channel, "emit", output.append)

    child, hello = channel.start((Path("."), marker), [], {"client": "test"}, previous=info if upgrade else None)
    try:
        assert hello["serverInfo"]["name"] == "rah"
        assert child.live and child.idle()
        assert child.projects == ["initial"]
        assert child.startup_late_log == [{"text": "startup"}]
        assert len(child.startup_notices) == (1 if upgrade else 2)
        assert not output
    finally:
        child.close()


@pytest.mark.parametrize(("failure", "expected"), [
    ("init_error", channel.Rejected),
    ("host_info_error", channel.Rejected),
    ("tools_list_error", channel.Rejected),
    ("swapped_payloads", KeyError),
    ("duplicate_id", queue.Empty),
    ("deadline", queue.Empty),
    ("eof", ConnectionError),
    ("session_mismatch", channel.Rejected),
    ("bad_catalog", channel.Rejected),
])
def test_start_pipelined_failures_fail_closed(monkeypatch, failure, expected):
    marker = dict(module="build", tag="stable", patch_series="patches")
    core = ["host_info", "game_run", "project_switch", "project_package"]
    info = dict(ready=True, build_id="build", redot={"tag": "stable"}, patch_series="patches",
                session="sess", project_alias="initial", projects=["initial"], project={},
                mode="data", denied=[], tool_count=len(core), addons=[], notices=[{"kind": "manifest_missing"}])
    tools = [dict(name=name, inputSchema={"type": "object"}) for name in core]
    incoming, output, sent = queue.Queue(), [], []

    def on_send(msg):
        sent.append(msg)
        if msg.get("method") == "initialize":
            if failure == "init_error":
                incoming.put(channel.encode({"jsonrpc": "2.0", "id": msg["id"], "error": {"code": -32603, "message": "init"}}))
            else:
                incoming.put(channel.encode({
                    "jsonrpc": "2.0", "id": msg["id"],
                    "result": {"serverInfo": {"name": "rah"}, "capabilities": {"tools": {"listChanged": True}}},
                }))
        elif msg.get("method") == "tools/list":
            host_id, list_id = sent[2]["id"], msg["id"]
            host_result = {"structuredContent": info, "_meta": {"rah/late_log": [{"text": "leaked"}]}}
            list_result = {"tools": tools[:-1] if failure == "bad_catalog" else tools}
            if failure == "host_info_error":
                incoming.put(channel.encode({"jsonrpc": "2.0", "id": host_id, "result": {**host_result, "isError": True}}))
                incoming.put(channel.encode({"jsonrpc": "2.0", "id": list_id, "result": list_result}))
            elif failure == "tools_list_error":
                incoming.put(channel.encode({"jsonrpc": "2.0", "id": list_id, "error": {"code": -32603, "message": "list"}}))
            elif failure == "swapped_payloads":
                incoming.put(channel.encode({"jsonrpc": "2.0", "id": host_id, "result": list_result}))
                incoming.put(channel.encode({"jsonrpc": "2.0", "id": list_id, "result": host_result}))
            elif failure == "duplicate_id":
                incoming.put(channel.encode({"jsonrpc": "2.0", "id": host_id, "result": host_result}))
                incoming.put(channel.encode({"jsonrpc": "2.0", "id": host_id, "result": host_result}))
            elif failure == "deadline":
                incoming.put(channel.encode({"jsonrpc": "2.0", "id": host_id, "result": host_result}))
            elif failure == "eof":
                incoming.put(channel.encode({"jsonrpc": "2.0", "id": host_id, "result": host_result}))
                incoming.put(None)
            else:
                incoming.put(channel.encode({"jsonrpc": "2.0", "id": list_id, "result": list_result}))
                incoming.put(channel.encode({"jsonrpc": "2.0", "id": host_id, "result": host_result}))

    class Stdin:
        def write(self, line):
            on_send(json.loads(line))

        def flush(self):
            pass

        def close(self):
            incoming.put(None)

    process = SimpleNamespace(stdin=Stdin(), stdout=io.BytesIO(), returncode=0, wait=lambda timeout=None: 0)
    monkeypatch.setattr(channel.subprocess, "Popen", lambda *a, **kw: process)
    monkeypatch.setattr(channel, "lines", lambda stream: iter(incoming.get, None))
    monkeypatch.setattr(channel, "emit", output.append)
    if failure in ("duplicate_id", "deadline"):
        monkeypatch.setattr(channel.time, "monotonic", lambda: 179.85 if len(sent) >= 4 else 0.0)

    previous = {**info, "session": "other"} if failure == "session_mismatch" else None
    with pytest.raises(expected):
        channel.start((Path("."), marker), [], {}, previous=previous)
    assert process.stdout.closed
    assert not output
    if failure == "init_error":
        assert [m.get("method") for m in sent] == ["initialize"]
    else:
        assert [m.get("method") for m in sent] == ["initialize", "notifications/initialized", "tools/call", "tools/list"]


def test_interruption_reminder_uses_only_current_button_verdicts():
    native = {"kind": "adapter_hung", "addon": "a", "op": "press", "tool": "a_press"}
    existing = [{"kind": "manifest_missing"}, native]
    button = dict(op="press", tool="a_press", route="button", state="hung", diff={"reason": "interrupted_call"})
    others = [dict(button, state="verified"), dict(button, state="unverified"), dict(button, route="method"),
              dict(button, diff={"reason": "timeout"}), dict(button, diff=None), dict(button, tool=None), None]
    info = dict(notices=existing, addons=[
        {"id": "a", "adapters": {"ops": [button]}},
        {"id": "legacy"}, {"id": "empty", "adapters": None},
        {"id": "other", "adapters": {"ops": others}},
        {"id": "b", "adapters": {"ops": [dict(button, tool="b_press")] * 2}},
    ])
    notices = channel.startup_notices(info)
    assert existing == [{"kind": "manifest_missing"}, native]
    assert notices[:-1] == existing
    assert notices[-1] == dict(native, addon="b", tool="b_press", message=notices[-1]["message"])
    assert "transaction_list" in notices[-1]["message"] and "addons_adapter_verify" in notices[-1]["message"]


def assert_catalog_pinned(catalog):
    if sys.platform == "win32":
        with pytest.raises(PermissionError):
            catalog.open("ab").close()
        with pytest.raises(PermissionError):
            catalog.unlink()


@pytest.mark.parametrize("failure", [None, "identity", "no_reply"])
def test_cold_connection_reports_only_verified_editor_interruptions(tmp_path, monkeypatch, failure):
    (tmp_path / "channel.json").write_text('{"current":"new","previous":"old"}')
    catalog = tmp_path / "projects.json"
    catalog.write_bytes(b"{}")
    names = ["host_info", "game_run", "project_switch", "project_package"]
    output = []

    class Child:
        def __init__(self, key, args):
            assert_catalog_pinned(catalog)
            self.key = key
            self.startup_late_log = [{"text": key}]

        def send(self, line):
            assert json.loads(line)["method"] == "notifications/initialized"

        def forward(self, line, msg):
            self.send(line)

        def request(self, method, params, deadline):
            assert method == "initialize"
            return dict(serverInfo={"name": "rah"}, capabilities={"tools": {"listChanged": True}})

        def requests(self, calls, deadline):
            assert calls == (("tools/call", {"name": "host_info", "arguments": {}}), ("tools/list", {}))
            if self.key == "new" and failure == "no_reply":
                raise queue.Empty
            rejected = self.key == "new" and failure == "identity"
            button = dict(op="press", route="button", tool="a_press", state="hung",
                          diff={"reason": "interrupted_call", "detail": "private"})
            group = dict(id="rejected" if rejected else "a", enabled=False, tools=["a_press"], adapters={"ops": [button]})
            info = dict(ready=True, build_id="wrong" if rejected else self.key, redot={"tag": "stable"},
                        patch_series="patches", projects=["initial"], tool_count=5, addons=[group],
                        notices=[{"kind": "adapter_hung", "message": "rejected"}] if rejected else [])
            return [{"structuredContent": info},
                    {"tools": [dict(name=name, inputSchema={"type": "object"}) for name in names]}]

        def close(self):
            pass

    monkeypatch.setattr(channel, "Backend", Child)
    monkeypatch.setattr(channel, "release", lambda root, key: (key, dict(module=key, tag="stable", patch_series="patches")))
    monkeypatch.setattr(channel, "emit", lambda line: output.append(json.loads(line)))
    monkeypatch.setattr(sys, "stdin", io.TextIOWrapper(io.BytesIO()))

    def requests(stream):
        yield channel.encode({"method": "initialize", "id": 1})
        assert len(output) == 1 and output[0]["id"] == 1
        yield channel.encode({"method": "notifications/initialized"})
        yield channel.encode({"method": "notifications/initialized"})

    monkeypatch.setattr(channel, "client_lines", requests)
    channel.serve(tmp_path, [], "data", catalog)
    catalog.unlink()
    warnings = [row["params"]["data"] for row in output[1:]]
    if failure:
        assert warnings.pop(0).startswith("Release failed startup checks.")
    assert len(warnings) == 2
    assert warnings[1] == {"late_log": [{"text": "old" if failure else "new"}]}
    notice, = warnings[0]["notices"]
    assert notice["kind"] == "adapter_hung" and notice["tool"] == "a_press" and notice["addon"] == "a"
    assert "rejected" not in json.dumps(output) and "private" not in json.dumps(output)


@pytest.mark.parametrize("state", [{"upgrade_ready": False}, {"project_alias": "other"},
                                   {"mode": "gpu"}, {"addons": [{"enabled": True}]}])
def test_transient_editor_state_defers(state):
    info = dict(upgrade_ready=True, project_alias="initial", mode="data", addons=[{"enabled": False}])
    assert channel.can_upgrade(info, "data")
    assert not channel.can_upgrade({**info, **state}, "data")


@pytest.mark.parametrize("failure", ["exit", "partial", "closed"])
def test_launcher_exit_finishes_unanswered_calls_while_client_input_stays_open(tmp_path, failure):
    (tmp_path / "channel.json").write_text('{"current":"a"}')
    # Keep both stdio pipes real. The stand-in launcher answers one request,
    # accepts two more, and exits without replying to either.
    launcher = """
import json, os, sys
for index, line in enumerate(sys.stdin.buffer):
    msg = json.loads(line)
    print(msg["id"], file=sys.stderr, flush=True)
    if index == 0:
        print(json.dumps({"jsonrpc":"2.0", "id":msg["id"], "result":{}}), flush=True)
    if index == 2:
        if sys.argv[1] == "partial":
            print('{"jsonrpc":', end="", flush=True)
        if sys.argv[1] == "closed":
            os.close(1)
            sys.stdin.buffer.read()
        sys.exit(7)
"""
    supervisor = """
import subprocess, sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
import rah_channel as channel
spawn = subprocess.Popen
def start(folder, args, params):
    child = channel.Backend(folder, args)
    child.projects = []
    child.startup_notices = []
    child.live = True
    return child, {}
channel.release = lambda root, key: root
channel.start = start
python = getattr(sys, "_base_executable", sys.executable)
subprocess.Popen = lambda cmd, **kw: spawn([python, "-I", "-B", "-c", *sys.argv[3:]], **kw)
try:
    channel.serve(Path(sys.argv[2]), [], "data")
except channel.FAILURES:
    sys.exit(1)
"""
    args = [sys.executable, "-I", "-B", "-c", supervisor, str(Path(channel.__file__).parent), str(tmp_path), launcher, failure]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as client:
        try:
            client.stdin.write(channel.encode({"method": "initialize", "id": 1}))
            client.stdin.write(channel.encode({"method": "notifications/initialized"}))
            for key in (2, "edit", 0):
                client.stdin.write(channel.encode({"method": "tools/call", "id": key, "params": {"name": "scene_save"}}))
            client.stdin.flush()
            assert client.wait(timeout=8) == 1
        finally:
            if client.poll() is None:
                client.kill()
        replies = [json.loads(line) for line in client.stdout]
        stderr = client.stderr.read().decode()
    assert stderr.splitlines()[:3] == ["2", "edit", "0"] and "Traceback" not in stderr
    assert "launcher exited with code 7" in stderr
    assert [row["id"] for row in replies[:2]] == [1, 2]
    assert all(row["result"] == {} for row in replies[:2])
    assert len(replies) == 4 and {row["id"] for row in replies[2:]} == {"edit", 0}
    for reply in replies[2:]:
        assert reply["error"]["code"] == -32603
        assert "outcome" in reply["error"]["message"] and "unknown" in reply["error"]["message"]


def test_failed_write_drains_real_reply_before_failing_unanswered_call(monkeypatch):
    replies, output = queue.Queue(), []
    process = SimpleNamespace(stdout=io.BytesIO(), stdin=io.BytesIO())
    monkeypatch.setattr(channel.subprocess, "Popen", lambda *a, **kw: process)
    monkeypatch.setattr(channel, "lines", lambda stream: iter(replies.get, None))
    monkeypatch.setattr(channel, "emit", lambda line: output.append(json.loads(line)))
    child = channel.Backend(Path("."), [])
    child.live = True
    child.forward(b"first", {"id": 1})

    def broken(line):
        replies.put(channel.encode({"id": 1, "result": {}}))
        replies.put(None)
        raise BrokenPipeError()

    child.send = broken
    with pytest.raises(BrokenPipeError):
        child.forward(b"second", {"id": 2})
    with pytest.raises(ConnectionError):
        child.forward(b"third", {"id": 3})
    assert [reply["id"] for reply in output] == [1, 2, 3]
    assert output[0]["result"] == {}
    assert "unknown" in output[1]["error"]["message"]
    assert "before" in output[2]["error"]["message"]


@pytest.mark.parametrize("held", [True, False, None])
def test_only_final_probe_requests_an_acknowledged_editor_hold(monkeypatch, held):
    sent = []
    child = channel.Backend.__new__(channel.Backend)
    child.upgrade_token = "a" * 64

    def request(method, params, deadline):
        sent.append((method, params))
        meta = {} if held is None else {"rah/upgrade_held": held}
        return {"structuredContent": {"upgrade_ready": True}, "_meta": meta}

    monkeypatch.setattr(child, "request", request)
    assert child.info(1)["upgrade_ready"]
    if held:
        assert child.info(1, hold=True)["upgrade_ready"]
    else:
        with pytest.raises(channel.HandoffUnavailable):
            child.info(1, hold=True)
    plain = {"name": "host_info", "arguments": {}}
    assert sent == [("tools/call", plain), ("tools/call", {**plain, "_meta": {"rah/upgrade": child.upgrade_token}})]


def test_expired_hold_cannot_replace_the_editor(monkeypatch):
    times = iter([10, 41])
    monkeypatch.setattr(channel.time, "monotonic", lambda: next(times))

    def info(deadline, *, hold):
        assert deadline == 40 and hold
        return dict(upgrade_ready=True, projects=[], project_alias="initial", mode="data", addons=[])

    child = SimpleNamespace(info=info, projects=[])
    assert channel.upgrade_info(child, "data", 1, hold=True) is None


def test_late_probe_reply_stays_private_and_cannot_answer_the_next_probe(monkeypatch):
    replies, output = queue.Queue(), queue.Queue()
    process = SimpleNamespace(stdout=io.BytesIO(), stdin=io.BytesIO())
    monkeypatch.setattr(channel.subprocess, "Popen", lambda *a, **kw: process)
    monkeypatch.setattr(channel, "lines", lambda stream: iter(replies.get, None))
    monkeypatch.setattr(channel, "emit", lambda line: output.put(json.loads(line)))
    child = channel.Backend(Path("."), [])
    child.live = True
    try:
        with pytest.raises(queue.Empty):
            child.info(time.monotonic())
        assert not child.idle()
        key = json.loads(process.stdin.getvalue())["id"]
        client = {"id": "client", "method": "tools/list"}
        child.forward(channel.encode(client), client)
        notices = [{"kind": "adapter_mismatch", "op": "stamp_note"}]
        stale = {"stale": True, "notices": notices}
        late = [{"text": "WARNING: delayed", "error": True, "main_thread": False}]
        meta = {"rah/late_log": late, "rah/log": [{"text": "private"}]}
        replies.put(channel.encode({"id": key, "result": {"structuredContent": stale, "_meta": meta}}))
        public = {"id": "client", "result": {"tools": [], "_meta": meta}}
        replies.put(channel.encode(public))
        warning = output.get(timeout=2)
        assert warning["method"] == "notifications/message" and "id" not in warning
        assert warning["params"]["data"] == {"notices": notices}
        assert output.get(timeout=2) == {"jsonrpc": "2.0", "method": "notifications/message",
                                        "params": {"logger": "rah", "level": "warning", "data": {"late_log": late}}}
        assert output.get(timeout=2) == public
        assert child.idle()

        for meta in (None, [], {"rah/late_log": "invalid"}, {"rah/late_log": []}):
            def respond(line):
                result = {"structuredContent": {"fresh": True}, "_meta": meta}
                replies.put(channel.encode({"id": json.loads(line)["id"], "result": result}))

            child.send = respond
            assert child.info(time.monotonic() + 2) == {"fresh": True}
            assert output.empty()
        child.send = lambda line: replies.put(None)
        with pytest.raises(ConnectionError, match="launcher stopped"):
            child.info(time.monotonic() + 2)
        with pytest.raises(ConnectionError, match="launcher stopped"):
            child.info(time.monotonic() + 2)
    finally:
        replies.put(None)
        child.reader.join(timeout=2)


def test_private_diagnostics_wait_for_startup_and_survive_a_live_error(monkeypatch):
    replies, output = queue.Queue(), []
    process = SimpleNamespace(stdout=io.BytesIO(), stdin=io.BytesIO())
    monkeypatch.setattr(channel.subprocess, "Popen", lambda *a, **kw: process)
    monkeypatch.setattr(channel, "lines", lambda stream: iter(replies.get, None))
    monkeypatch.setattr(channel, "emit", output.append)
    child = channel.Backend(Path("."), [])
    child.startup_notices = []
    rows = [{"text": f"WARNING: deferred {i}", "error": True, "main_thread": True} for i in range(130)]

    def respond(line):
        msg = json.loads(line)
        entries = rows if msg["method"] == "tools/call" else [{"text": "private"}]
        meta = {"rah/late_log": entries, "rah/log": [{"text": "private"}]}
        result = {"_meta": meta, "structuredContent": {"project": "private"}, "isError": child.live}
        replies.put(channel.encode({"id": msg["id"], "result": result}))

    child.send = respond
    try:
        child.info(time.monotonic() + 2)
        child.request("tools/list", {}, time.monotonic() + 2)
        assert not output
        child.live = True
        channel.notify_startup(child)
        assert not child.startup_late_log
        with pytest.raises(channel.Rejected):
            child.info(time.monotonic() + 2)
        batches = [json.loads(line)["params"]["data"]["late_log"] for line in output]
        assert [len(batch) for batch in batches] == [64, 64, 2] * 2
        assert [row for batch in batches for row in batch] == rows * 2
        assert all(b"private" not in line and len(line) <= channel.LINE_LIMIT for line in output)
    finally:
        replies.put(None)
        child.reader.join(timeout=2)


@pytest.mark.parametrize("edit", [b'{"other":"two"}', b'{"other":"one","added":"two"}', b'{}',
                                  b'{', b'{"other": "one"}', pytest.param(b' ' * 65537, id="oversized"), None])
def test_catalog_edit_preserves_running_launcher_until_restored(tmp_path, monkeypatch, edit):
    pointer, catalog = tmp_path / "channel.json", tmp_path / "projects.json"
    original = b'{"other":"one"}'
    catalog.write_bytes(original)
    pointer.write_text('{"current":"a"}')
    output, starts, stops, calls = [], [], [], []

    class Child:
        projects = ["initial", "other"]
        startup_notices = []
        startup_late_log = []

        def __init__(self, key):
            self.key = key

        def idle(self):
            return True

        def info(self, deadline, *, hold=False):
            return dict(upgrade_ready=True, projects=self.projects, project_alias="initial", mode="data", addons=[])

        def forward(self, line, msg):
            calls.append((self.key, msg["id"]))

        def close(self):
            stops.append(self.key)

    def start(key, *args):
        starts.append(key)
        assert catalog.read_bytes() == original
        assert_catalog_pinned(catalog)
        return Child(key), {}

    def requests(current):
        yield channel.encode({"id": 1, "method": "initialize"})
        yield channel.encode({"method": "notifications/initialized"})
        pointer.write_text('{"current":"b","previous":"a"}')
        if edit is None:
            catalog.unlink()
        else:
            catalog.write_bytes(edit)
        for key in (2, 3):
            yield channel.encode({"id": key, "method": "tools/list"})
        assert starts == ["a"] and not stops
        assert calls == [("a", 2), ("a", 3)]
        assert len(output) == 2 and "project catalog" in output[1]["params"]["data"]
        catalog.write_bytes(original)
        yield channel.encode({"id": 4, "method": "tools/list"})

    monkeypatch.setattr(channel, "emit", lambda line: output.append(json.loads(line)))
    monkeypatch.setattr(channel, "client_lines", requests)
    monkeypatch.setattr(channel, "release", lambda root, key: key)
    monkeypatch.setattr(channel, "start", start)
    monkeypatch.setattr(sys, "argv", ["rah_channel.py", "--project", "home", "--session", "demo", "--projects", str(catalog)])
    monkeypatch.setattr(channel, "__file__", str(tmp_path / "rah_channel.py"))
    channel.main()
    assert starts == stops == ["a", "b"] and calls[-1] == ("b", 4)
    assert len(output) == 3 and output[-1]["method"] == "notifications/tools/list_changed"
    catalog.unlink()  # Both successful starts released the file.


@pytest.mark.skipif(sys.platform != "win32", reason="Windows launcher file sharing")
def test_catalog_guard_refuses_existing_writer(tmp_path):
    catalog = tmp_path / "projects.json"
    catalog.write_bytes(b"{}")
    with catalog.open("ab"):
        with channel.project_catalog(catalog) as content:
            assert content is None
    catalog.unlink()


@pytest.mark.parametrize("failure", ["none", "startup", "integrity", "deferred", "timeout", "recovery", "notices",
                                    "probe_exit", "both_failed", "late_edit", "late_projects", "late_addon",
                                    "late_timeout", "late_recovery", "late_exit", "legacy"])
def test_discovery_replaces_only_idle_child_once(tmp_path, monkeypatch, failure):
    path = tmp_path / "channel.json"
    path.write_text('{"current":"a"}')
    catalog = tmp_path / "projects.json"
    catalog.write_bytes(b"{}")
    output, started, forwarded = [], [], []
    verified = []
    retry = failure.startswith("late_") or failure in ("deferred", "timeout", "recovery")
    monkeypatch.setattr(channel, "emit", lambda line: output.append(json.loads(line)))

    class Child:
        projects = ["initial"]

        def __init__(self, name):
            self.name = name
            self.busy = False
            self.startup_notices = [{"kind": "adapter_hung", "tool": name}] if failure == "notices" else None
            self.startup_late_log = [{"text": name}] if failure in ("notices", "startup") else []

        def idle(self):
            return not self.busy

        def info(self, deadline, *, hold=False):
            final = verified[-2:] == ["b", "a"]
            assert hold == final
            if final:
                assert_catalog_pinned(catalog)
                verified.clear()
                if failure == "legacy":
                    assert len(forwarded) == 2
                    raise channel.HandoffUnavailable
                if failure.startswith("late_") and len(forwarded) < 4:
                    if failure == "late_exit":
                        raise ConnectionError("launcher stopped")
                    if failure == "late_timeout":
                        raise queue.Empty
                    if failure == "late_recovery":
                        raise channel.Rejected("private probe failed")
                    return dict(projects=[] if failure == "late_projects" else self.projects,
                                upgrade_ready=failure != "late_edit", project_alias="initial", mode="data",
                                addons=[{"enabled": failure == "late_addon"}])
            if failure == "probe_exit":
                raise ConnectionError("launcher stopped")
            if failure == "timeout" and len(forwarded) < 4:
                raise queue.Empty
            if failure == "recovery" and len(forwarded) < 4:
                raise channel.Rejected("private probe failed")
            ready = failure != "deferred" or len(forwarded) >= 4
            return dict(projects=self.projects, upgrade_ready=ready, project_alias="initial", mode="data", addons=[],
                        project="saved during verification" if final else "original")

        def forward(self, line, msg):
            forwarded.append((self.name, msg["id"]))
            if msg["id"] == 2:
                path.write_text('{"current":"b","previous":"a"}')
                self.busy = True
            else:
                self.busy = False

        def close(self):
            pass

    def release(root, key):
        if started:
            if failure in ("deferred", "timeout", "recovery"):
                assert len(forwarded) >= 4
            verified.append(key)
        if failure == "integrity" and key == "b":
            raise channel.Rejected()
        return key

    def start(key, args, params, previous=None):
        assert_catalog_pinned(catalog)
        if started:
            assert previous["project"] == "saved during verification"
        started.append(key)
        if (failure == "startup" and key == "b") or (failure == "both_failed" and len(started) > 1):
            raise channel.Rejected()
        return Child(key), {}

    monkeypatch.setattr(channel, "release", release)
    monkeypatch.setattr(channel, "start", start)
    requests = [{"method": "initialize", "id": 1}, {"method": "notifications/initialized"},
                {"method": "tools/call", "params": {"name": "node_set_property"}, "id": 2},
                {"method": "tools/list", "id": 3}, {"method": "tools/call", "params": {"name": "host_info"}, "id": 4},
                {"method": "tools/list", "id": 5}, {"method": "tools/list", "id": 6}]
    monkeypatch.setattr(channel, "client_lines", lambda current: map(channel.encode, requests))
    monkeypatch.setattr(sys, "stdin", io.TextIOWrapper(io.BytesIO()))
    if failure in ("probe_exit", "late_exit", "both_failed"):
        with pytest.raises((ConnectionError, channel.Rejected)):
            channel.serve(tmp_path, [], "data", catalog)
        catalog.unlink()
        assert forwarded == [("a", 2), ("a", 3)]
        assert len(output) == 2 and output[1]["id"] == 4
        assert output[1]["error"]["code"] == -32603 and "before" in output[1]["error"]["message"]
        return
    channel.serve(tmp_path, [], "data", catalog)
    catalog.unlink()
    last = "b" if failure in ("none", "notices") else "a"
    resumed = "b" if retry else last
    assert forwarded == [("a", 2), ("a", 3), (last, 4), (last, 5), (resumed, 6)]
    assert started == {"startup": ["a", "b", "a"], "integrity": ["a"], "legacy": ["a"]}.get(failure, ["a", "b"])
    events = [entry.get("method") for entry in output]
    assert events.count("notifications/tools/list_changed") == int(failure not in ("integrity", "legacy"))
    if failure == "legacy":
        assert len(output) == 2 and "Reconnect" in output[1]["params"]["data"]
    elif retry:
        assert len(output) == 3 and output[1]["params"]["data"].startswith("Upgrade deferred.")
        assert events[-1] == "notifications/tools/list_changed"
    elif failure == "notices":
        assert output[0]["id"] == 1
        assert [m["params"]["data"] for m in output[1:-1]] == [
            {"notices": [{"kind": "adapter_hung", "tool": "a"}]}, {"late_log": [{"text": "a"}]},
            {"notices": [{"kind": "adapter_hung", "tool": "b"}]}, {"late_log": [{"text": "b"}]}]
        assert events[-1] == "notifications/tools/list_changed"
    elif failure == "startup":
        data = [m["params"]["data"] for m in output[1:-1]]
        assert data[0] == data[2] == {"late_log": [{"text": "a"}]}
        assert data[1].startswith("Upgrade failed startup checks.")
        assert events[-1] == "notifications/tools/list_changed"
    else:
        assert events.count("notifications/message") == int(failure != "none")
