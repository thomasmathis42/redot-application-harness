"""Handoff (M3) gate: bridge discovery, conflict checks, atomic apply and exact revert."""

from __future__ import annotations

from pathlib import Path
import base64
import concurrent.futures
import hashlib
import hmac
import http.client
import http.server
import json
import os
import re
import secrets
import shutil
import socket
import stat
import subprocess
import sys
import threading
import time

import rah_build  # noqa: E402
import rah_crashes  # noqa: E402

from .common import CONSOLE_EXE, EDITOR_EXE, ProcessJob, REPO, addons_stock_diagnostic, crash_detail, fresh_fixture, initialize, inside, isolated_env, problem_lines, record, run_bounded, start_client, stock_crash
from .protocol import protocol_error_details, protocol_has_path, protocol_snapshot


class HandoffFailure(RuntimeError):
    """Only fixed, gate-owned diagnostic strings may cross this boundary."""


def handoff_check_exit(code, flavor, quit_acknowledged):
    if code == 0:
        return False
    if flavor == "stock" and quit_acknowledged and code in rah_crashes.AV_CODES:
        return True  # Candidate only; handoff_exit_output must identify the trace.
    raise HandoffFailure("person editor crashed" if code is not None else "person editor did not exit")


def handoff_exit_output(code, flavor, acknowledged, text, quit_end, notes, *, label="handoff"):
    crashed = handoff_check_exit(code, flavor, acknowledged)
    if crashed:
        handoff_require(quit_end is not None, "quit acknowledgement log boundary missing")
        crash = stock_crash(text, quit_end, label, notes if notes is not None else [],
                            identity=(("addons/rah_bridge/", "addons/rah_gate_quit/"), ()))
        handoff_require(crash.post_quit and crash.kind == "E21", "person editor crash " + crash_detail(crash))
    if flavor != "stock" or not acknowledged or quit_end is None:
        return text
    return handoff_stock_output(text, quit_end, crashed, label)


def handoff_stock_output(text, quit_end, crashed, label):
    # Only this process's acknowledged shutdown can use stock exceptions.
    shutdown = text[quit_end:]
    unexpected = problem_lines(shutdown, stock=True)
    ignored = len(problem_lines(shutdown)) - len(unexpected)
    if ignored:
        print(f"[NOTE] {label}-stock: {ignored} known shutdown diagnostics", flush=True)
    if crashed or ignored:
        return text[:quit_end] + "".join(line + "\n" for line in unexpected)
    return text


def handoff_finish_person(output, start, code, flavor, acknowledged, notes, label):
    """Keep each editor's diagnostics separate, even when a crash interrupts shutdown."""
    text = "".join(output[start:])
    end = handoff_helper_quit_end(text)
    try:
        output[start:] = [handoff_exit_output(code, flavor, acknowledged, text, end, notes, label=label)]
    except HandoffFailure:
        # A known leak must not turn an otherwise retryable crash into a second failure.
        if flavor == "stock" and acknowledged and end is not None:
            output[start:] = [handoff_stock_output(text, end, True, label)]
        raise


def handoff_helper_quit_end(text):
    matches = list(re.finditer(r"(?m)^RAH gate quit acknowledged\r?\n", text))
    return matches[-1].end() if matches else None


def handoff_require(ok, message: str) -> None:
    if not ok:
        raise HandoffFailure(message)


def handoff_http_raw(bridge: dict, endpoint: str, body=None, *, token=None, origin=False, on_request_sent=None):
    # No proxy or redirect handling: credentials stay on this loopback connection.
    connection = http.client.HTTPConnection("127.0.0.1", bridge["port"], timeout=75)
    headers = {"Content-Type": "application/json"}
    if token is not None:
        headers["Authorization"] = "Bearer " + token
    if origin:
        headers["Origin"] = "https://example.invalid"
    try:
        connection.request("POST", "/v1/" + endpoint, json.dumps(body or {}), headers)
        if on_request_sent:
            on_request_sent()
        response = connection.getresponse()
        payload = response.read(4 * 1024 * 1024 + 1)
        handoff_require(len(payload) <= 4 * 1024 * 1024, "bridge response too large")
        return response.status, json.loads(payload) if payload and response.status == 200 else {}
    finally:
        connection.close()


def handoff_http(bridge: dict, endpoint: str, body=None, *, token=None, origin=False, on_request_sent=None):
    nonce = secrets.token_hex(32)
    code, hello = handoff_http_raw(bridge, "hello", {"nonce": nonce}, origin=origin)
    if origin:
        return code, hello
    expected = hmac.new(bridge["token"].encode(), nonce.encode(), hashlib.sha256).hexdigest()
    proof = hello.get("proof")
    handoff_require(code == 200 and isinstance(proof, str) and re.fullmatch(r"[0-9a-f]{64}", proof)
                    and hmac.compare_digest(proof, expected),
                    "bridge proof failed")
    if endpoint == "hello":
        return code, hello
    return handoff_http_raw(bridge, endpoint, body,
                            token=bridge["token"] if token is None else token,
                            **({"on_request_sent": on_request_sent} if on_request_sent else {}))


def handoff_request_quit(bridge, proc):
    """Only a successful bridge response acknowledges normal quit."""
    code, data = handoff_http(bridge, "test/quit", {})
    acknowledged = code == 200 and data.get("quitting") is True
    handoff_require(acknowledged, "person quit was not acknowledged")
    return proc.wait(timeout=30), acknowledged


def handoff_header_auth(bridge: dict, endpoint: str = "handoff/apply"):
    # Advertise a large body, but never send it. Authentication must happen now.
    with socket.create_connection(("127.0.0.1", bridge["port"]), timeout=5) as peer:
        peer.settimeout(5)
        peer.sendall(("POST /v1/%s HTTP/1.1\r\n"
                      "Host: 127.0.0.1:%d\r\nContent-Length: 33554432\r\n"
                      "Content-Type: application/json\r\n\r\n" % (endpoint, bridge["port"])).encode())
        response = b""
        while b"\r\n\r\n" not in response and len(response) < 16384:
            chunk = peer.recv(4096)
            if not chunk:
                break
            response += chunk
        handoff_require(response.startswith(b"HTTP/1.1 401"), "header authentication did not refuse")
        while peer.recv(4096):
            pass


def handoff_fake_listener(project: Path, bridge_file: Path, call, live):
    received = []

    class Listener(http.server.BaseHTTPRequestHandler):
        def do_POST(self):
            received.append((self.path, self.headers.get("Authorization")))
            # Do not read or retain bodies: an old client might send project data.
            payload = b'{"proof":"wrong"}'
            self.send_response(200)
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)

        def log_message(self, *args):
            pass

    original = bridge_file.read_bytes()
    record = json.loads(original)
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Listener)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        record.update(port=server.server_port, pid=os.getpid())
        bridge_file.write_text(json.dumps(record), encoding="utf-8")
        result = handoff_unchanged(project, lambda: call("handoff_apply"),
                                   "bridge_unavailable", live=live)
        handoff_require(result.get("detail") == "proof_failed", "sandbox proof failure detail missing")
        handoff_require(received and all(auth is None for _, auth in received),
                        "fake listener received credentials")
        handoff_require(all(path == "/v1/hello" for path, _ in received),
                        "fake listener received privileged request")
    finally:
        bridge_file.write_bytes(original)
        server.shutdown()
        server.server_close()
        thread.join(timeout=5)


def handoff_watchdog(job: ProcessJob, seconds: float):
    """Terminate the entire job on a wall-clock deadline, including blocked requests."""
    expired = threading.Event()

    def terminate():
        expired.set()
        if job.handle:
            job.api.TerminateJobObject(job.handle, 1)

    timer = threading.Timer(seconds, terminate)
    timer.daemon = True
    timer.start()
    return timer, expired


def handoff_bridge_file(project: Path, env: dict) -> Path:
    value = project.resolve().as_posix().rstrip("/")
    if os.name == "nt":
        value = value.lower()
    project_id = hashlib.sha256(value.encode("utf-8")).hexdigest()[:16]
    return Path(env["APPDATA"]) / "Redot" / "rah" / ("bridge-" + project_id + ".json")


def handoff_wait_ready(bridge: dict, proc, timeout=300) -> None:
    """Wait until the bridge says the editor is not scanning, twice, a second apart."""
    deadline = time.monotonic() + timeout
    streak = 0
    while time.monotonic() < deadline:
        handoff_require(proc.poll() is None, "person editor exited before it was ready")
        status, data = handoff_http(bridge, "hello", {})
        streak = streak + 1 if status == 200 and data.get("ready") is True else 0
        if streak >= 2:
            return
        time.sleep(1)
    raise HandoffFailure("person editor never finished scanning")


def handoff_wait_bridge(path: Path, proc, timeout=60, previous_pid=None) -> dict:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        handoff_require(proc.poll() is None, "person editor exited before bridge discovery")
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
            if (data.get("pid") != previous_pid
                    and type(data.get("port")) is int and 0 < data["port"] < 65536
                    and isinstance(data.get("token"), str)
                    and re.fullmatch(r"[0-9a-fA-F]{64}", data["token"])):
                return data
        except (OSError, ValueError):
            pass
        time.sleep(0.1)
    raise HandoffFailure("bridge discovery timed out")


def handoff_unchanged(project: Path, action, status: str, reason=None, *, live=None):
    before = protocol_snapshot(project)
    settings = live() if live else None
    try:
        data = action()
    finally:
        handoff_require(protocol_snapshot(project) == before, "refused operation changed project files")
        if live:
            handoff_require(live() == settings, "refused operation changed live settings")
    handoff_require(data.get("status") == status, "handoff refusal status differs")
    if reason:
        reasons = (reason,) if isinstance(reason, str) else reason
        handoff_require(any(row.get("reason") in reasons for row in data.get("refused", [])),
                        "handoff refusal reason missing")
    return data


def handoff_scenario(project: Path, workspace: Path, call, bridge, stop_person, rah: bool, round_two=None):
    """Contract scenario; call and bridge are injectable for fault-detection tests."""
    scene = "res://main.tscn"
    key = "application/config/description"
    target = project / "main.tscn"

    def rpc(endpoint, body=None):
        code, data = bridge(endpoint, body)
        handoff_require(code == 200 and isinstance(data, dict) and not data.get("error"),
                        "bridge request failed")
        return data

    hooks = HandoffTestHooks(rpc)

    def refuse(action, status, reason=None):
        return handoff_unchanged(project, action, status, reason,
                                 live=lambda: hooks.get_setting(key))

    def edit(text):
        call("node_set_property", {"scene": scene, "node": "Label", "property": "text", "value": text})

    def apply():
        result = call("handoff_apply")
        handoff_require(result.get("status") == "applied" and result.get("restore_id"),
                        "handoff apply failed")
        handoff_require(not result.get("refused"), "successful apply contains refusals")
        return result

    hello = rpc("hello")
    handoff_require(isinstance(hello.get("version_info"), dict) and hello.get("redot_version")
                    and hello.get("bridge_version") and hello.get("project_id")
                    and hello.get("rah_build") is rah, "bridge hello differs")
    # M6C-D45: live mode is advertised by a RAH editor's bridge only; stock Redot never says so.
    handoff_require(("live" in hello) is rah and (not rah or hello["live"].get("api") == 1), "bridge hello live section differs")
    def auth_refusal(endpoint, expected, **kw):
        code, _ = bridge(endpoint, **kw)
        handoff_require(code == expected, "bridge authentication refusal differs")
        return {"status": "refused"}
    refuse(lambda: auth_refusal("handoff/list", 401, token="invalid"), "refused")
    refuse(lambda: auth_refusal("hello", 403, origin=True), "refused")
    status = call("handoff_status")
    handoff_require(status.get("bridge", {}).get("found") is True
                    and status["bridge"].get("compatible") is True
                    and status["bridge"].get("rah_build") is rah, "sandbox bridge discovery differs")
    hooks.close_scene(scene)
    original_setting = hooks.get_setting(key)
    handoff_require("value" in original_setting, "setting hook lacks value")
    handoff_require(original_setting.get("root_project_indexed") is False,
                    "project.godot already in the editor file index before apply")
    baseline = protocol_snapshot(project)
    edit("handoff first")
    call("settings_set", {"key": key, "value": "handoff setting"})
    # A plain file exercises creation/removal without importer-generated sidecars.
    call("rah_test_write", {"path": "res://handoff-created.txt", "text": "handoff created\n"})
    call("rah_test_write", {"path": "res://handoff-delete.txt", "text": "", "delete": True})
    call("rah_test_write", {"path": "res://handoff-moved.txt", "text": "handoff move\n"})
    call("rah_test_write", {"path": "res://handoff-move.txt", "text": "", "delete": True})
    before_prepare = protocol_snapshot(workspace)
    prepare = call("handoff_prepare")
    handoff_require(protocol_snapshot(workspace) == before_prepare
                    and protocol_snapshot(project) == baseline, "prepare wrote project files")
    changes = {row["path"].removeprefix("res://"): row for row in prepare.get("changes", [])}
    handoff_require(changes.get("main.tscn", {}).get("text_diff"), "prepare lacks scene text diff")
    handoff_require(any(row.get("key") == key for row in changes.get("project.godot", {}).get("settings", [])),
                    "prepare lacks changed setting")
    applied = apply()
    handoff_require(protocol_snapshot(project) == protocol_snapshot(workspace), "applied project differs from workspace")
    applied_setting = hooks.get_setting(key)
    handoff_require(applied_setting.get("value") == "handoff setting", "person setting was not updated")
    handoff_require(applied_setting.get("root_project_indexed") is False,
                    "apply left project.godot in the editor file index")
    handoff_require(not call("handoff_prepare").get("changes"), "apply did not advance origin")
    call("handoff_revert", {"restore_id": applied["restore_id"]})
    handoff_require(protocol_snapshot(project) == baseline, "revert did not restore every project byte")
    handoff_require(not (project / "handoff-created.txt").exists(), "revert retained created file")
    restored_setting = hooks.get_setting(key)
    handoff_require(restored_setting.get("root_project_indexed") is False,
                    "revert left project.godot in the editor file index")
    handoff_require(restored_setting == original_setting, "revert did not restore live setting")
    handoff_require(call("handoff_prepare").get("changes"), "revert did not restore origin")
    history = call("handoff_status").get("handoffs", [])
    handoff_require(any(row.get("restore_id") == applied["restore_id"] and row.get("reverted") is True
                        for row in history), "reverted handoff absent from status")

    # Keep multiple pending writes: a refusal must not partially apply other entries.
    original_scene = target.read_bytes()
    target.write_bytes(original_scene + b"\n; person edit\n")
    refuse(lambda: call("handoff_apply"), "refused", "conflict")
    target.write_bytes(original_scene)
    hooks.open_scene(scene)
    reload_observed = True
    if rah:
        hooks.mark_unsaved(scene)
        refuse(lambda: call("handoff_apply"), "refused", "unsaved")
        hooks.close_scene(scene)
        hooks.open_scene(scene)
    else:
        refuse(lambda: call("handoff_apply"), "refused", "open_scene")
        hooks.close_scene(scene)
    apply()
    handoff_require(target.read_bytes() == (workspace / "main.tscn").read_bytes(), "scene apply bytes differ")
    if rah:
        # The contract does not specify a live scene-read hook. Require observable
        # reload evidence rather than silently treating a disk write as a reload.
        live = hooks.open_scene(scene)
        reload_observed = live.get("properties", {}).get("Label", {}).get("text") == "handoff first"
    hooks.close_scene(scene)
    edit("handoff next")
    presets = workspace / "export_presets.cfg"
    previous = presets.read_bytes() if presets.exists() else None
    call("rah_test_write", {"path": "res://export_presets.cfg", "text": "; handoff unsupported\n"})
    prepared = call("handoff_prepare")
    handoff_require(any(p.removeprefix("res://") == "export_presets.cfg" for p in prepared.get("unsupported", [])),
                    "prepare lacks unsupported presets")
    refuse(lambda: call("handoff_apply"), "refused", "unsupported")
    if previous is None:
        call("rah_test_write", {"path": "res://export_presets.cfg", "text": "", "delete": True})
    else:
        call("rah_test_write", {"path": "res://export_presets.cfg", "text": base64.b64encode(previous).decode("ascii"),
                                 "base64": True})
    mismatch = dict(hello["version_info"])
    mismatch["major"] = int(mismatch.get("major", 0)) + 1
    hooks.version_override(mismatch)
    try:
        refuse(lambda: call("handoff_apply"), "version_mismatch")
    finally:
        hooks.version_override(hello["version_info"])
    if round_two:
        round_two()
    stop_person()
    # There is no live editor left to query. Disk atomicity still applies; the
    # live-setting snapshots above cover every refusal while the editor is running.
    handoff_unchanged(project, lambda: call("handoff_apply"), "bridge_unavailable")
    handoff_require(reload_observed, "clean scene reload observation missing or stale")


def handoff_stage(rpc, handoff_id: str, path: str, data: bytes):
    digest = hashlib.sha256(data).hexdigest()
    chunk_size = 16 * 1024 * 1024
    for offset in range(0, max(1, len(data)), chunk_size):
        chunk = data[offset:offset + chunk_size]
        reply = rpc("handoff/stage", {"handoff_id": handoff_id, "path": path,
                    "sha256": digest, "size": len(data), "offset": offset,
                    "data": base64.b64encode(chunk).decode("ascii")})
        handoff_require(reply.get("received") == offset + len(chunk)
                        and reply.get("complete") is (offset + len(chunk) == len(data)),
                        "staging acknowledgement differs")
    return digest


def handoff_warning(result: dict, code: str) -> bool:
    return any((isinstance(w, str) and code in w)
               or (isinstance(w, dict) and w.get("code", w.get("reason")) == code)
               for w in result.get("warnings", []))


class HandoffTestHooks:
    """Test-only bridge contract; endpoint names and request shapes live here."""
    def __init__(self, rpc):
        self.rpc = rpc

    def edit_after_write(self, path, text=None, kind="file"):
        body = {"path": path, "kind": kind}
        if text is not None:
            body["text"] = text
        return self.rpc("test/edit_after_write", body)

    def delay_apply(self, milliseconds, phase=None):
        body = {"milliseconds": milliseconds}
        if phase is not None:
            body["phase"] = phase
        return self.rpc("test/delay_apply", body)

    def fail_next_write(self, step, nth=1):
        return self.rpc("test/fail_next_write", {"step": step, "nth": nth})

    def crash_after_actions(self, count):
        return self.rpc("test/crash_after_actions", {"count": count})

    def delete_restore_copy(self, restore_id, path):
        return self.rpc("test/delete_restore_copy", {"restore_id": restore_id, "path": path})

    def quit(self):
        return self.rpc("test/quit", {})

    @staticmethod
    def request_process_quit(project, pid):
        (project / (".godot/rah-gate-quit-" + str(pid))).write_text("quit", encoding="utf-8")

    @staticmethod
    def process_quit_acknowledged(project, pid):
        ack = project / (".godot/rah-gate-quit-" + str(pid) + ".ack")
        return ack.is_file() and ack.read_text(encoding="utf-8") == "quit"

    def write_before_replace(self, path, text):
        return self.rpc("test/write_before_replace", {"path": path, "text": text})

    def corrupt_next_write(self, nth=1):
        return self.rpc("test/corrupt_next_write", {"nth": nth})

    def drop_response(self, endpoint):
        return self.rpc("test/drop_response", {"endpoint": endpoint})

    def reenable_plugin(self):
        return self.rpc("test/reenable_plugin", {})

    def fail_outcome_store(self):
        return self.rpc("test/fail_outcome_store", {})

    def force_aside(self, enabled):
        return self.rpc("test/force_aside", {"enabled": enabled})

    def open_help(self):
        return self.rpc("test/open_help", {})

    def open_scene(self, path):
        return self.rpc("test/open_scene", {"path": path})

    def close_scene(self, path):
        return self.rpc("test/close_scene", {"path": path})

    def mark_unsaved(self, path):
        return self.rpc("test/mark_unsaved", {"path": path})

    def get_setting(self, key):
        return self.rpc("test/get_setting", {"key": key})

    def version_override(self, version_info):
        return self.rpc("test/version_override", {"version_info": version_info})

    def open_script(self, path):
        return self.rpc("test/open_script", {"path": path})

    def set_script_text(self, path, text, saved=None):
        body = {"path": path, "text": text}
        if saved is not None:
            body["saved"] = saved
        return self.rpc("test/set_script_text", body)

    def get_script_text(self, path):
        return self.rpc("test/get_script_text", {"path": path})

    def open_resource(self, path):
        return self.rpc("test/open_resource", {"path": path})

    def close_resource(self, path):
        return self.rpc("test/close_resource", {"path": path})

    def mark_resource_unsaved(self, path):
        return self.rpc("test/mark_resource_unsaved", {"path": path})

    def is_resource_unsaved(self, path):
        return self.rpc("test/is_resource_unsaved", {"path": path})

    def live_busy(self, enabled):
        return self.rpc("test/live_busy", {"enabled": enabled})

    def save_scene(self, path):
        return self.rpc("test/save_scene", {"path": path})

    def live_native_busy(self, kind):
        return self.rpc("test/live_native_busy", {"kind": kind})

    def inspect_node(self, scene, node):
        return self.rpc("test/inspect_node", {"scene": scene, "node": node})

    def inspector_merge(self, scene, node, prop, live_value, person_value):
        return self.rpc("test/inspector_merge", {"scene": scene, "node": node, "property": prop,
                                                  "live_value": live_value, "person_value": person_value})

    def open_animation(self, scene, player, animation, pin=None):
        body = {"scene": scene, "player": player, "animation": animation}
        if pin is not None:
            body["pin"] = bool(pin)
        return self.rpc("test/open_animation", body)

    def person_undo(self):
        return self.rpc("test/person_undo", {})

    def person_redo(self):
        return self.rpc("test/person_redo", {})


def handoff_sidecar_actions(project: Path, rpc, version):
    """Refuse mismatched sidecar actions before any file in the set is written."""
    print("[handoff] sidecar-action refusals", flush=True)
    asset = "res://rah-sidecar-action.txt"
    destination = "res://rah-sidecar-destination.txt"
    base = project / asset.removeprefix("res://")
    base.write_bytes(b"asset before\n")
    origin = hashlib.sha256(base.read_bytes()).hexdigest()
    try:
        for suffix in (".uid", ".import"):
            side = asset + suffix
            side_file = project / side.removeprefix("res://")
            old = b"uid://babcdefghijk\n" if suffix == ".uid" else b'[remap]\nimporter="keep"\n'
            side_file.write_bytes(old)
            try:
                for op in ("delete", "move"):
                    for side_op in ("change", "add", "delete", "move"):
                        if op == side_op == "delete":
                            continue
                        body = {"handoff_id": "gate-" + secrets.token_hex(12),
                                "version_info": version, "changes": []}
                        row = {"op": op, "path": asset if op == "delete" else destination,
                               "origin_sha256": origin}
                        if op == "move":
                            row["from"] = asset
                        side_row = {"op": side_op, "path": side,
                                    "origin_sha256": hashlib.sha256(old).hexdigest()}
                        if side_op in ("change", "add"):
                            # An add with identical bytes is otherwise a no-op.
                            data = old + b"\n" if side_op == "change" else old
                            side_row["new_sha256"] = handoff_stage(rpc, body["handoff_id"], side, data)
                            side_row["size"] = len(data)
                        elif side_op == "move":
                            side_row.update(path="res://rah-sidecar-wrong.txt" + suffix, **{"from": side})
                        extra = "res://rah-sidecar-extra.txt"
                        extra_hash = handoff_stage(rpc, body["handoff_id"], extra, b"must not be written\n")
                        body["changes"] = [row, side_row, {"op": "add", "path": extra,
                                                         "new_sha256": extra_hash}]
                        for endpoint in ("handoff/check", "handoff/apply"):
                            result = handoff_unchanged(project, lambda: rpc(endpoint, body), "refused", "invalid")
                            handoff_require(any(r.get("reason") == "invalid" and r.get("detail") == "sidecar_action"
                                                and r.get("path") == side and r.get("asset") == asset
                                                and r.get("expected_path") == row["path"] + suffix
                                                for r in result.get("refused", [])), "sidecar action refusal missing paths")
                        rpc("handoff/abort", {"handoff_id": body["handoff_id"]})
            finally:
                side_file.unlink(missing_ok=True)
    finally:
        base.unlink(missing_ok=True)


def handoff_round_two(project: Path, workspace: Path, call, bridge, bridge_data, bridge_file: Path, rah: bool):
    """Round-two contract, run against both editors after the original scenario."""
    key = "application/config/description"
    input_key = "input/rah_gate_action"

    def rpc(endpoint, body=None):
        status, data = bridge(endpoint, body)
        handoff_require(status == 200 and isinstance(data, dict) and not data.get("error"),
                        "round two bridge request failed")
        return data

    def live():
        return [hooks.get_setting(k) for k in (key, input_key, "rah_gate/unrelated")]

    def refuse(action, reason, status="refused"):
        return handoff_unchanged(project, action, status, reason, live=live)

    hooks = HandoffTestHooks(rpc)
    version = rpc("hello")["version_info"]

    def request(changes=(), **kw):
        return {"handoff_id": "gate-" + secrets.token_hex(12), "version_info": dict(version),
                "changes": list(changes), **kw}

    def entry(body, path, data=None, *, source=None):
        target = project / path.removeprefix("res://")
        old = project / source.removeprefix("res://") if source else target
        row = {"path": path, "op": "move" if source else "delete" if data is None else
               "change" if old.exists() else "add",
               "origin_sha256": hashlib.sha256(old.read_bytes()).hexdigest() if old.exists() else None,
               "new_sha256": None, "size": len(data) if data is not None else 0}
        if source:
            row["from"] = source
        if data is not None:
            row["new_sha256"] = handoff_stage(rpc, body["handoff_id"], path, data)
        body["changes"].append(row)
        return row

    def apply(body, warning_codes=()):
        result = rpc("handoff/apply", body)
        warnings = result.get("warnings", [])
        handoff_require(isinstance(warnings, list)
                        and all(isinstance(w, dict) and set(w) >= {"code", "path", "detail"}
                                for w in warnings)
                        and sorted(w["code"] for w in warnings) == sorted(warning_codes),
                        "round two apply warnings differ")
        handoff_require(result.get("status") == ("applied_with_warnings" if warnings else "applied")
                        and result.get("restore_id"), "round two apply failed")
        points = rpc("handoff/list").get("restore_points", [])
        handoff_require(any(p.get("handoff_id") == body["handoff_id"]
                            and p.get("restore_id") == result["restore_id"]
                            and p.get("state") == "complete" and p.get("time") is not None
                            for p in points), "complete restore point absent from list")
        return result

    def revert(result, **kw):
        answer = rpc("handoff/revert", {"restore_id": result["restore_id"], **kw})
        handoff_require(answer.get("status") == "reverted", "round two revert failed")
        handoff_require(any(p.get("restore_id") == result["restore_id"] and p.get("state") == "reverted"
                            for p in rpc("handoff/list").get("restore_points", [])),
                        "reverted restore point absent from list")
        return answer

    # Verify auth without sending the advertised body; snapshot even on timeout.
    def header_check():
        handoff_header_auth(bridge_data)
        return {"status": "refused"}
    refuse(header_check, None)
    handoff_fake_listener(project, bridge_file, call, live)

    # Direct bridge calls bypass the sandbox's early version guard.
    for field in ("major", "minor", "patch"):
        overridden = dict(version)
        overridden[field] = int(version[field]) + 0.5
        hooks.version_override(overridden)
        try:
            refuse(lambda: call("handoff_apply"), None, "version_mismatch")
        finally:
            hooks.version_override(version)
        bad = request()
        bad["version_info"][field] = int(version[field]) + 0.5
        refuse(lambda: rpc("handoff/apply", bad), None, "version_mismatch")
    bad = request()
    bad["version_info"]["major"] += 1
    refuse(lambda: rpc("handoff/apply", bad), None, "version_mismatch")
    unknown = request()
    unknown["version_info"]["hash"] = "unknown"
    hooks.version_override(unknown["version_info"])
    try:
        handoff_require(call("handoff_status").get("bridge", {}).get("compatible") is True,
                        "sandbox treated unknown hash as mismatch")
    finally:
        hooks.version_override(version)
    result = apply(unknown, ("no_hash",))
    handoff_require(result.get("warnings"), "missing hash warning absent")
    revert(result)

    # Missing staging cannot be mistaken for an empty file or accepted on check.
    missing = request([{"path": "res://rah-gate-missing.bin", "op": "add", "origin_sha256": None,
                        "new_sha256": hashlib.sha256(b"missing").hexdigest(), "size": 7}])
    for endpoint in ("handoff/check", "handoff/apply"):
        refuse(lambda: rpc(endpoint, missing), "invalid")
    for path in ("res://addons/rah_bridge/gate.txt", "res://.godot/gate.txt", "res://.git/gate.txt"):
        body = request()
        entry(body, "res://rah-gate-companion.txt", b"must not write")
        entry(body, path, b"refuse")
        reason = "unsupported" if "addons/" in path else ("unsupported", "invalid")
        refuse(lambda: rpc("handoff/check", body), reason)
        refuse(lambda: rpc("handoff/apply", body), reason)
        rpc("handoff/abort", {"handoff_id": body["handoff_id"]})
    if os.name == "nt":
        for path in ("res://.GODOT/gate.txt", "res://Addons/RAH_BRIDGE/gate.txt"):
            body = request()
            entry(body, path, b"refuse")
            refuse(lambda: rpc("handoff/apply", body), ("unsupported", "invalid"))
        body = request()
        entry(body, "res://rah-gate-case.txt", b"one")
        entry(body, "res://RAH-GATE-CASE.txt", b"two")
        refuse(lambda: rpc("handoff/apply", body), "case_conflict")
        alias = project / "rah-gate-case.txt"
        alias.write_bytes(b"case source")
        try:
            body = request()
            entry(body, "res://RAH-GATE-CASE.txt", alias.read_bytes(), source="res://rah-gate-case.txt")
            refuse(lambda: rpc("handoff/apply", body), "unsupported")
        finally:
            alias.unlink()

    # Junction creation needs no symlink privilege on Windows. Only remove the link.
    outside = project.parent / ("gate-link-target-" + secrets.token_hex(4))
    outside.mkdir()
    (outside / "sentinel.txt").write_bytes(b"outside")
    link = project / "rah-gate-link"
    try:
        if os.name == "nt":
            completed = subprocess.run(["powershell", "-NoProfile", "-Command",
                "New-Item -ItemType Junction -Path $env:RAH_GATE_LINK -Target $env:RAH_GATE_TARGET | Out-Null"],
                env={**os.environ, "RAH_GATE_LINK": str(link), "RAH_GATE_TARGET": str(outside)},
                capture_output=True, timeout=15)
            handoff_require(completed.returncode == 0, "link fixture unavailable")
        else:
            link.symlink_to(outside, target_is_directory=True)
        body = request()
        entry(body, "res://rah-gate-link/sentinel.txt", b"must not escape")
        before = protocol_snapshot(outside)
        try:
            refuse(lambda: rpc("handoff/apply", body), "link")
        finally:
            handoff_require(protocol_snapshot(outside) == before, "link target changed")
    finally:
        if link.exists():
            if os.name == "nt":
                link.rmdir()
            else:
                link.unlink()

    # Binary staging exceeds one maximum-size chunk; check must leave the project alone.
    before = protocol_snapshot(project)
    body = request()
    binary = bytes(range(256)) * 65537
    entry(body, "res://rah-gate-binary.bin", binary)
    handoff_require(protocol_snapshot(project) == before, "staging wrote project files")
    handoff_unchanged(project, lambda: rpc("handoff/check", body), "ok", live=live)
    result = apply(body)
    handoff_require((project / "rah-gate-binary.bin").read_bytes() == binary, "binary apply differs")
    revert(result)
    handoff_require(protocol_snapshot(project) == before, "binary revert differs")
    rpc("handoff/abort", {"handoff_id": body["handoff_id"]})

    handoff_sidecar_actions(project, rpc, version)

    # Both sidecar types must be independent entries with origin hashes.
    for suffix in (".uid", ".import"):
        base = project / "rah-gate-sidecar.txt"
        sidecar = project / (base.name + suffix)
        base.write_bytes(b"sidecar source")
        # Keep mode is a real editor import setting with no importer outputs.
        sidecar_bytes = b"uid://babcdefghijk\n" if suffix == ".uid" else b'[remap]\nimporter="keep"\n'
        sidecar.write_bytes(sidecar_bytes)
        before = protocol_snapshot(project)
        missing = request()
        entry(missing, "res://rah-gate-moved.txt", base.read_bytes(), source="res://" + base.name)
        refuse(lambda: rpc("handoff/apply", missing), "sidecar_missing")
        deleting = request()
        entry(deleting, "res://" + base.name)
        refuse(lambda: rpc("handoff/apply", deleting), "sidecar_missing")
        entry(missing, "res://rah-gate-moved.txt" + suffix, sidecar.read_bytes(), source="res://" + sidecar.name)
        result = apply(missing)
        handoff_require(not base.exists() and not sidecar.exists()
                        and (project / "rah-gate-moved.txt").read_bytes() == b"sidecar source"
                        and (project / ("rah-gate-moved.txt" + suffix)).read_bytes() == sidecar_bytes,
                        "explicit sidecar move differs")
        revert(result)
        handoff_require(protocol_snapshot(project) == before, "sidecar revert differs")
        base.unlink()
        sidecar.unlink()

    # Post-apply edits must be protected, including by a recoverable force backup.
    before = protocol_snapshot(project)
    body = request()
    path = "res://rah-gate-person.txt"
    entry(body, path, b"applied")
    result = apply(body)
    (project / "rah-gate-person.txt").write_bytes(b"person edit")
    refuse(lambda: rpc("handoff/revert", {"restore_id": result["restore_id"]}), "conflict")
    forced = revert(result, force=True)
    backup = forced.get("pre_revert_restore_id")
    handoff_require(backup and backup != result["restore_id"], "force backup absent")
    handoff_require(protocol_snapshot(project) == before, "force revert differs")
    revert({"restore_id": backup})
    handoff_require((project / "rah-gate-person.txt").read_bytes() == b"person edit", "force backup lost edit")
    (project / "rah-gate-person.txt").unlink()

    # A new person scene depending on an applied scene prevents its deletion on revert.
    body = request()
    scene_bytes = b'[gd_scene format=3]\n\n[node name="Dependency" type="Node"]\n'
    entry(body, "res://rah-gate-dependency.tscn", scene_bytes)
    result = apply(body)
    dependent = project / "rah-gate-dependent.tscn"
    dependent.write_text('[gd_scene load_steps=2 format=3]\n'
        '[ext_resource type="PackedScene" path="res://rah-gate-dependency.tscn" id="1"]\n'
        '[node name="Dependent" instance=ExtResource("1")]\n', encoding="utf-8")
    refuse(lambda: rpc("handoff/revert", {"restore_id": result["restore_id"]}), "dependent")
    dependent.unlink()
    revert(result)

    # Per-key revert keeps an unrelated later setting, both on disk and live.
    original = hooks.get_setting(key)
    body = request([{"op": "change", "path": "res://project.godot", "settings": [
        {"key": key, "origin": original["text"], "value": '"round two"'}]}])
    result = apply(body)
    other_key = "rah_gate/unrelated"
    later = apply(request([{"op": "change", "path": "res://project.godot", "settings": [
        {"key": other_key, "origin": None, "value": '"person setting"'}]}]))
    answer = revert(result)
    handoff_require(handoff_warning(answer, "settings_restored_by_key")
                    or answer.get("settings_restored_by_key") is True, "per-key revert not reported")
    handoff_require(hooks.get_setting(key) == original
                    and hooks.get_setting(other_key).get("value") == "person setting"
                    and 'unrelated="person setting"' in (project / "project.godot").read_text(),
                    "per-key revert lost setting")
    revert(later)

    # Dirty scripts use real editor tabs. Reset to the original saved text after refusal.
    script = project / "rah_gate_script.gd"
    script.write_text("extends Node\n", encoding="utf-8")
    hooks.open_script("res://" + script.name)
    hooks.set_script_text("res://" + script.name, "extends Node\n# person edit\n")
    body = request()
    entry(body, "res://" + script.name, b"extends Node\n# handoff\n")
    refuse(lambda: rpc("handoff/apply", body), "unsaved")
    hooks.set_script_text("res://" + script.name, script.read_text(), saved=True)

    # The hook runs after writes, before the scan/reload completes.
    hooks.edit_after_write("res://" + script.name, "extends Node\n# late person edit\n", "script")
    result = apply(body, ("stale_tab",))
    handoff_require(result.get("status") == "applied_with_warnings" and handoff_warning(result, "stale_tab"),
                    "late tab edit warning absent")
    handoff_require("# late person edit" in hooks.get_script_text("res://" + script.name).get("text", ""),
                    "late tab edit discarded")
    hooks.set_script_text("res://" + script.name, script.read_text(), saved=True)
    revert(result)
    body = request()
    entry(body, "res://rah-gate-late.txt", b"handoff")
    hooks.edit_after_write("res://rah-gate-late.txt", "person save", "file")
    result = apply(body, ("overwritten_during_apply",))
    handoff_require(result.get("status") == "applied_with_warnings"
                    and handoff_warning(result, "overwritten_during_apply")
                    and (project / "rah-gate-late.txt").read_bytes() == b"person save", "late disk edit not reported")
    revert(result, force=True)

    resource = project / "rah_gate_resource.tres"
    resource.write_text('[gd_resource type="Resource" format=3]\n[resource]\nresource_name="before"\n', encoding="utf-8")
    hooks.open_resource("res://" + resource.name)
    body = request()
    entry(body, "res://" + resource.name, resource.read_bytes().replace(b"before", b"after"))
    refuse(lambda: rpc("handoff/apply", body), "open_resource")
    if rah:
        hooks.mark_resource_unsaved("res://" + resource.name)
        observed = hooks.is_resource_unsaved("res://" + resource.name)
        handoff_require(observed.get("unsaved") is True, "resource unsaved query failed")
        refuse(lambda: rpc("handoff/apply", body), "unsaved")
    hooks.close_resource("res://" + resource.name)

    # The sandbox must serialize InputEvent objects and emit explicit sidecar entries.
    input_text = '{"deadzone": 0.5, "events": [Object(InputEventKey,"physical_keycode":65)]}'
    call("settings_set", {"key": input_key, "create": True,
                           "value": {"type": "Dictionary", "text": input_text}})
    for name, text in (("rah-gate-sandbox.txt", "sandbox sidecar"),
                       ("rah-gate-sandbox.txt.uid", "uid://cabcdefghijk\n")):
        call("rah_test_write", {"path": "res://" + name, "text": text})
    (workspace / "rah-gate-sandbox.bin").write_bytes(binary)
    prepared = call("handoff_prepare")
    changes = {r["path"]: r for r in prepared.get("changes", [])}
    handoff_require("res://rah-gate-sandbox.txt.uid" in changes
                    and "origin_sha256" in changes["res://rah-gate-sandbox.txt.uid"], "sandbox sidecar entry absent")
    # Direct scenarios changed unrelated person settings; pending sandbox description is unchanged.
    hooks.delay_apply(35000)
    start = time.monotonic()
    result = call("handoff_apply")
    handoff_require(time.monotonic() - start >= 30, "delay hook did not cross sandbox timeout")
    handoff_require(result.get("status") in ("applied", "applied_with_warnings") and result.get("restore_id")
                    and result.get("reconciled") is True, "timeout not reconciled")
    points = rpc("handoff/list").get("restore_points", [])
    handoff_require(any(p.get("restore_id") == result["restore_id"] and p.get("handoff_id")
                        and p.get("state") == "complete" for p in points), "reconciled handoff absent from list")
    handoff_require(any(p.get("restore_id") == result["restore_id"] for p in
                        call("handoff_status").get("handoffs", [])), "reconciled handoff absent from history")
    value = hooks.get_setting(input_key)
    handoff_require("InputEventKey" in value.get("text", "") and '65' in value["text"], "input event did not round-trip")
    handoff_require((project / "rah-gate-sandbox.txt.uid").read_bytes() ==
                    (workspace / "rah-gate-sandbox.txt.uid").read_bytes(), "sandbox sidecar bytes differ")
    handoff_require((project / "rah-gate-sandbox.bin").read_bytes() == binary,
                    "sandbox multi-chunk bytes differ")
    before_revert = hooks.get_setting(input_key)
    handoff_require(before_revert.get("exists") is True, "input setting missing")
    answer = call("handoff_revert", {"restore_id": result["restore_id"]})
    handoff_require(answer.get("status") == "reverted"
                    and hooks.get_setting(input_key).get("exists") is False,
                    "input action revert failed")


def handoff_sample_present(target: Path, action):
    """Observe the target throughout a deliberately failed replacement."""
    stop = threading.Event()
    missing = threading.Event()
    samples = []

    def sample():
        while not stop.is_set():
            samples.append(True)
            if not target.is_file():
                missing.set()
            stop.wait(0.001)

    thread = threading.Thread(target=sample, daemon=True)
    thread.start()
    try:
        return action()
    finally:
        stop.set()
        thread.join(timeout=5)
        handoff_require(samples and not missing.is_set() and target.is_file(),
                        "replace target was missing")


def handoff_partial_snapshot(project: Path, before: dict, after: dict, allowed):
    current = protocol_snapshot(project)
    handoff_require(set(current) == set(before) == set(after)
                    and all(current[p] in (before[p], after[p]) if p in allowed
                            else current[p] == before[p] for p in current),
                    "recovery changed unrelated project files")


def handoff_pending_probe(project, bridge_file, call, live, http_status=None, accepted_refusal=False):
    """Lose an accepted apply at the transport boundary, then reconnect to the editor."""
    original = bridge_file.read_bytes()
    real = json.loads(original)
    seen = threading.Event()
    relay_failed = threading.Event()
    reconcile = {"enabled": False, "busy": False, "ready": True}

    class RelayServer(http.server.ThreadingHTTPServer):
        def handle_error(self, request, client_address):
            # Default server diagnostics include local traceback paths.
            relay_failed.set()

    class Listener(http.server.BaseHTTPRequestHandler):
        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers.get("Content-Length", 0))))
            endpoint = self.path.removeprefix("/v1/")
            if endpoint == "handoff/apply":
                seen.set()
                if accepted_refusal:
                    handoff_http_raw(real, endpoint, body, token=real["token"])
                if http_status is not None:
                    self.send_response(http_status)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                self.close_connection = True
                return
            if endpoint == "handoff/list" and seen.is_set() and not accepted_refusal and not reconcile["enabled"]:
                # Discovery becomes unavailable until the real editor is restored.
                self.close_connection = True
                return
            code, data = handoff_http_raw(real, endpoint, body,
                token=self.headers.get("Authorization", "").removeprefix("Bearer ") or None)
            if endpoint == "hello" and reconcile["enabled"]:
                data["ready"], data["busy"] = reconcile["ready"], reconcile["busy"]
            payload = json.dumps(data).encode()
            self.send_response(code)
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)

        def log_message(self, *args):
            pass

    server = RelayServer(("127.0.0.1", 0), Listener)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        bridge_file.write_text(json.dumps({**real, "port": server.server_port, "pid": os.getpid()}), encoding="utf-8")
        result = handoff_unchanged(project, lambda: call("handoff_apply"),
            "refused" if accepted_refusal else "not_applied" if http_status is not None else "unknown_outcome",
            "conflict" if accepted_refusal else None, live=live)
        handoff_require(seen.is_set(), "pending probe never received apply")
        if http_status is not None:
            handoff_require(result.get("http_status") == http_status, "apply HTTP refusal lost status")
        elif not accepted_refusal:
            reconcile["enabled"] = True
            handoff_pending_age(project, call, live, set_busy=lambda value: reconcile.update(busy=value),
                                set_ready=lambda value: reconcile.update(ready=value))
    finally:
        bridge_file.write_bytes(original)
        server.shutdown()
        server.server_close()
        thread.join(timeout=5)
    handoff_require(not relay_failed.is_set(), "pending relay failed")
    if accepted_refusal:
        code, points = handoff_http(real, "handoff/list")
        handoff_require(code == 200 and any(p.get("handoff_id") == result.get("handoff_id")
            and p.get("state") == "refused" and not p.get("restore_id")
            for p in points.get("restore_points", [])), "refused outcome not recorded")
    handoff_require(not call("handoff_status").get("reconciliation"), "pending outcome stayed stuck")


def handoff_pending_age(project, call, live, timeout=100, set_busy=lambda value: None,
                        set_ready=lambda value: None, grace=91):
    """A just-sent lost request cannot be cleared until deadline plus grace elapsed."""
    result = handoff_unchanged(project, lambda: call("handoff_status").get("reconciliation", {}),
                               "unknown_outcome", live=live)
    identity = result.get("handoff_id")
    handoff_require(identity, "young pending identity missing")
    start = time.monotonic()
    # Also observe idle after the 60-second request deadline but before its
    # additional 30-second grace has expired; checking only age zero misses it.
    while time.monotonic() - start < grace * 2 / 3:
        time.sleep(1)
    young = handoff_unchanged(project, lambda: call("handoff_status").get("reconciliation", {}),
                              "unknown_outcome", live=live)
    handoff_require(young.get("handoff_id") == identity, "pending grace identity changed")
    set_busy(True)
    while time.monotonic() - start < grace:
        time.sleep(1)
    busy = handoff_unchanged(project, lambda: call("handoff_status").get("reconciliation", {}),
                             "unknown_outcome", live=live)
    handoff_require(busy.get("handoff_id") == identity, "busy pending identity changed")
    set_busy(False)
    set_ready(False)
    unready = handoff_unchanged(project, lambda: call("handoff_status").get("reconciliation", {}),
                                "unknown_outcome", live=live)
    handoff_require(unready.get("handoff_id") == identity, "unready pending identity changed")
    set_ready(True)
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        before, setting = protocol_snapshot(project), live()
        try:
            result = call("handoff_status").get("reconciliation", {})
        finally:
            handoff_require(protocol_snapshot(project) == before and live() == setting,
                            "pending reconciliation changed project")
        handoff_require(result.get("handoff_id") == identity, "pending identity changed")
        if result.get("status") == "not_applied":
            return
        handoff_require(result.get("status") == "unknown_outcome", "pending cleared without final outcome")
        time.sleep(1)
    raise HandoffFailure("old idle pending did not clear")


def handoff_finish_pending(call, rpc, pending, timeout=90):
    handoff_require(pending.get("status") == "finishing" and pending.get("handoff_id"),
                    "scan did not remain finishing")
    points = rpc("handoff/list").get("restore_points", [])
    handoff_require(any(p.get("handoff_id") == pending["handoff_id"] and p.get("state") == "finishing"
                        for p in points), "finishing point absent")
    final = call("handoff_status").get("reconciliation", {})
    handoff_require(final.get("status") == "finishing", "scan pending cleared early")
    deadline = time.monotonic() + timeout
    while final.get("status") == "finishing" and time.monotonic() < deadline:
        time.sleep(0.5)
        final = call("handoff_status").get("reconciliation", {})
    handoff_require(final.get("status") == "applied_with_warnings" and final.get("restore_id")
                    and final.get("handoff_id") == pending["handoff_id"]
                    and handoff_warning(final, "overwritten_during_apply"), "scan reconciliation lost warnings")
    return final


def handoff_round_three(project, workspace, call, bridge, bridge_file, rah, restart_person, second_person):
    """Faults and recovery required by the round-three owner decisions."""
    def rpc(endpoint, body=None):
        code, data = bridge(endpoint, body)
        handoff_require(code == 200 and isinstance(data, dict) and not data.get("error"),
                        "round three bridge request failed")
        return data

    hooks = HandoffTestHooks(rpc)
    version = rpc("hello")["version_info"]
    key = "application/config/description"
    live = lambda: hooks.get_setting(key)

    def request():
        return {"handoff_id": "gate-" + secrets.token_hex(12), "version_info": version, "changes": []}

    def entry(body, name, data=None):
        target = project / name
        path = "res://" + name
        body["changes"].append({"path": path,
            "op": "delete" if data is None else "change" if target.exists() else "add",
            "origin_sha256": hashlib.sha256(target.read_bytes()).hexdigest() if target.exists() else None,
            "new_sha256": handoff_stage(rpc, body["handoff_id"], path, data) if data is not None else None,
            "size": len(data) if data is not None else 0})

    def settings(value):
        body = request()
        body["changes"].append({"op": "change", "path": "res://project.godot", "settings": [
            {"key": key, "origin": live()["text"], "value": value}]})
        return body

    def apply(body):
        result = rpc("handoff/apply", body)
        handoff_require(result.get("status") == "applied" and result.get("restore_id"),
                        "round three apply failed")
        return result

    def revert(result):
        answer = rpc("handoff/revert", {"restore_id": result["restore_id"]})
        handoff_require(answer.get("status") == "reverted", "round three revert failed")
        return answer

    def point(result, state):
        rows = rpc("handoff/list").get("restore_points", [])
        handoff_require(any(p.get("restore_id") == result["restore_id"] and p.get("state") == state
                            for p in rows), "recovery point state differs")

    second_person()
    discovery = json.loads(bridge_file.read_bytes())
    code, _ = handoff_http_raw(discovery, "hello", {"padding": "x" * 4096})
    handoff_require(code == 413, "hello accepted a body over 4 KiB")
    oversized = {"handoff_id": "gate-cap", "path": "res://cap.bin", "sha256": "a" * 64,
                 "size": 2 * 1024 ** 3 + 1, "offset": 0, "data": ""}
    code, _ = bridge("handoff/stage", oversized)
    handoff_require(code == 413, "staging accepted a file over the handoff cap")
    names = ("rah-round-three-a.txt", "rah-round-three-b.txt")
    for name in names:
        (project / name).write_bytes(b"before\n")
    baseline = protocol_snapshot(project)
    body = request()
    for name in names:
        entry(body, name, b"after\n")

    # A replacement fault must restore the entire project, including the failed entry.
    for step, nth in (("temp", 2), ("aside", 2), ("place", 1), ("place", 2)):
        hooks.fail_next_write(step, nth)
        action = lambda: handoff_unchanged(project, lambda: rpc("handoff/apply", body), "failed", live=live)
        # Closed-temp verification now uses the permitted aside scheme. A place
        # failure may expose its rename gap; exact final presence is still required
        # by the full snapshot. Earlier failures must never move the target aside.
        result = action() if step == "place" else handoff_sample_present(project / names[nth - 1], action)
        handoff_require(result.get("rollback", {}).get("complete") is True
                        and not result["rollback"].get("failed"), step + " rollback incomplete")
        point(result, "reverted")

    # Exercise the portable aside fallback independently of the native atomic path.
    # Its allowed single-rename visibility gap is not a continuous-presence claim.
    hooks.force_aside(True)
    try:
        for step in ("temp", "aside", "place"):
            hooks.fail_next_write(step, 2)
            failed = handoff_unchanged(project, lambda: rpc("handoff/apply", body), "failed", live=live)
            handoff_require(failed.get("rollback", {}).get("complete") is True,
                            "aside fallback rollback incomplete")
            point(failed, "reverted")
    finally:
        hooks.force_aside(False)

    body = request()
    for name in names:
        entry(body, name, b"after\n")
    result = apply(body)
    applied = protocol_snapshot(project)
    hooks.fail_next_write("place", 2)
    try:
        failed = rpc("handoff/revert", {"restore_id": result["restore_id"]})
    finally:
        handoff_partial_snapshot(project, baseline, applied, set(names))
    handoff_require(failed.get("status") == "failed" and failed.get("state") == "partially_reverted",
                    "failed revert state differs")
    point(result, "partially_reverted")
    revert(result)
    handoff_require(protocol_snapshot(project) == baseline, "revert retry bytes differ")

    # A refused manifest replacement must fail a revert before touching project bytes.
    body = request()
    for name in names:
        entry(body, name, b"after\n")
    result = apply(body)
    discovery = json.loads(bridge_file.read_bytes())
    store = bridge_file.parent / "restore" / discovery["project_id"]
    locked_manifest = store / result["restore_id"] / "manifest.json"
    locked_manifest.chmod(stat.S_IREAD)
    try:
        handoff_unchanged(project, lambda: rpc("handoff/revert", {"restore_id": result["restore_id"]}),
                          "failed", "write_failed", live=live)
    finally:
        locked_manifest.chmod(stat.S_IREAD | stat.S_IWRITE)
    revert(result)
    handoff_require(protocol_snapshot(project) == baseline, "manifest-failure retry bytes differ")

    body = request()
    for name in names:
        entry(body, name, b"after\n")
    hooks.crash_after_actions(1)
    disconnected = False
    try:
        rpc("handoff/apply", body)
    except (OSError, http.client.HTTPException):
        disconnected = True
    handoff_require(disconnected, "crash hook did not disconnect")
    crashed = protocol_snapshot(project)
    handoff_require(sum(crashed.get(name) == applied[name] for name in names) == 1,
                    "crash action count differs")
    handoff_partial_snapshot(project, baseline, applied, set(names))
    # Simulate the narrower crash window between aside and placement for the next
    # action, using the recorded recovery names. The editor is already terminated.
    discovery = json.loads(bridge_file.read_bytes())
    store = bridge_file.parent / "restore" / discovery["project_id"]
    matching = [p for p in store.glob("*/manifest.json")
                if json.loads(p.read_text())["handoff_id"] == body["handoff_id"]]
    handoff_require(len(matching) == 1, "crash restore manifest absent")
    manifest_file = matching[0]
    manifest = json.loads(manifest_file.read_text())
    interrupted = names[1]
    aside_name = interrupted + ".rah-old-" + manifest["restore_id"]
    temp_name = ".rah-tmp-" + manifest["restore_id"] + "-recovery"
    (project / interrupted).rename(project / aside_name)
    (project / temp_name).write_bytes(b"after\n")
    manifest["log"].append({"action": "write", "path": "res://" + interrupted,
        "state": "in_progress", "temp": "res://" + temp_name,
        "temp_sha256": hashlib.sha256(b"after\n").hexdigest(),
        "aside": "res://" + aside_name, "aside_sha256": hashlib.sha256(b"before\n").hexdigest()})
    manifest_file.write_text(json.dumps(manifest), encoding="utf-8")
    # The sole manifest is in the fallback location, as after a manifest aside rename.
    manifest_file.rename(manifest_file.with_name("manifest.json.rah-old-recovery"))
    restart_person()
    handoff_require((project / interrupted).read_bytes() == b"before\n"
                    and not (project / aside_name).exists() and not (project / temp_name).exists(),
                    "enable did not resolve recorded recovery files")
    rows = [p for p in rpc("handoff/list").get("restore_points", []) if p.get("handoff_id") == body["handoff_id"]]
    handoff_require(len(rows) == 1 and rows[0].get("state") == "incomplete", "crash point not incomplete")
    expected = dict(baseline)
    for name in names:
        expected[name] = applied[name]
    handoff_partial_snapshot(project, baseline, expected, set(names))
    revert(rows[0])
    handoff_require(protocol_snapshot(project) == baseline, "crash recovery bytes differ")

    # Revert crash hooks count durable done records as well as apply hooks do.
    body = request()
    for name in names:
        entry(body, name, b"after\n")
    result = apply(body)
    hooks.crash_after_actions(1)
    disconnected = False
    try:
        rpc("handoff/revert", {"restore_id": result["restore_id"]})
    except (OSError, http.client.HTTPException):
        disconnected = True
    handoff_require(disconnected, "revert crash hook did not disconnect")
    partial = protocol_snapshot(project)
    handoff_require(sum(partial.get(name) == baseline[name] for name in names) == 1,
                    "revert crash action count differs")
    restart_person()
    point(result, "partially_reverted")
    revert(result)
    handoff_require(protocol_snapshot(project) == baseline, "revert crash retry bytes differ")

    body = request()
    for name in names:
        entry(body, name, b"after\n")
    result = apply(body)
    hooks.delete_restore_copy(result["restore_id"], "res://" + names[0])
    handoff_unchanged(project, lambda: rpc("handoff/revert", {"restore_id": result["restore_id"]}),
                      "failed", "restore_copy_missing", live=live)
    # This deliberately damaged restore point cannot be used for fixture cleanup.
    for name in names:
        (project / name).write_bytes(b"before\n")

    # The apply check must include textual preload references and project main-scene references.
    dependency = project / "rah-round-three-dependency.tscn"
    dependency.write_bytes(b'[gd_scene format=3]\n[node name="Dependency" type="Node"]\n')
    script = project / "rah_round_three_dependent.gd"
    script.write_text('extends Node\nconst Scene = preload("res://rah-round-three-dependency.tscn")\n', encoding="utf-8")
    body = request()
    entry(body, dependency.name)
    handoff_unchanged(project, lambda: rpc("handoff/apply", body), "refused", "dependent", live=live)
    script.unlink()
    dependency.unlink()
    body = request()
    entry(body, "main.tscn")
    handoff_unchanged(project, lambda: rpc("handoff/apply", body), "refused", "dependent", live=live)

    project_file = project / "project.godot"
    original = project_file.read_bytes()
    body = settings('"round three"')
    try:
        project_file.write_bytes(original + b'\n[rah_round_three]\noutside="person"\n')
        handoff_unchanged(project, lambda: rpc("handoff/apply", body), "refused", "external_change", live=live)
    finally:
        project_file.write_bytes(original)

    result = apply(settings('"revert external check"'))
    applied_project = project_file.read_bytes()
    try:
        project_file.write_bytes(applied_project + b'\n[rah_round_three]\noutside="person"\n')
        handoff_unchanged(project, lambda: rpc("handoff/revert", {"restore_id": result["restore_id"]}),
                          "refused", "external_change", live=live)
    finally:
        project_file.write_bytes(applied_project)
    revert(result)

    # Reverting a force backup containing settings must work without force itself.
    before = protocol_snapshot(project)
    original_setting = live()["text"]
    original_project = project_file.read_bytes()
    first = apply(settings('"first"'))
    apply(settings('"second"'))
    second = protocol_snapshot(project)
    forced = rpc("handoff/revert", {"restore_id": first["restore_id"], "force": True})
    handoff_require(forced.get("status") == "reverted" and forced.get("pre_revert_restore_id"),
                    "settings force backup absent")
    revert({"restore_id": forced["pre_revert_restore_id"]})
    handoff_require(protocol_snapshot(project) == second and live().get("value") == "second",
                    "settings force backup differs")
    # Restore through the bridge to keep its live settings consistent.
    apply(settings(original_setting))
    project_file.write_bytes(original_project)
    handoff_require(protocol_snapshot(project) == before, "settings fixture cleanup differs")

    for value in ('{"deadzone":0.5,"events":[Object(InputEventKey,"script":null)]}',
                  '{"deadzone":0.5,"events":[Resource("res://rah_gate_resource.tres")]}'):
        body = request()
        body["changes"].append({"op": "change", "path": "res://project.godot", "settings": [
            {"key": "input/rah_round_three", "origin": None, "value": value}]})
        handoff_unchanged(project, lambda: rpc("handoff/apply", body), "refused", "invalid", live=live)

        def invalid_setting():
            call("settings_set", {"key": "input/rah_round_three", "create": True,
                "value": {"type": "Dictionary", "text": value}}, "invalid")
            return {"status": "refused"}

        handoff_unchanged(project, lambda: handoff_unchanged(workspace, invalid_setting, "refused"),
                          "refused", live=live)

    # The bridge rejects alias spellings and protected move sources independently.
    for path in ("res://bad./file.txt", "res://bad /file.txt", "res://FOO~1/file.txt"):
        body = request()
        body["changes"] = [{"op": "delete", "path": path, "origin_sha256": "a" * 64}]
        handoff_unchanged(project, lambda: rpc("handoff/apply", body), "refused", "invalid", live=live)
    body = request()
    body["changes"] = [{"op": "move", "from": "res://project.godot", "path": "res://renamed.godot",
        "origin_sha256": hashlib.sha256(project_file.read_bytes()).hexdigest()}]
    handoff_unchanged(project, lambda: rpc("handoff/apply", body), "refused", "unsupported", live=live)

    for value in (
        r'{"deadzone":0.5,"events":[Object (InputEventKey,"scr\u0069pt":null)]}',
        '{"deadzone":0.5,"events":[Object(InputEventJoypadButton,"keycode":1)]}',
        '{"deadzone":0.5,"events":[ExtResource ("res://rah_gate_resource.tres")]}',
        '{"deadzone":0.5,"events":[Object(InputEventKey,"keycode":Object(InputEventKey,))]}',
    ):
        body = request()
        body["changes"] = [{"op": "change", "path": "res://project.godot", "settings": [
            {"key": "input/rah_round_three", "origin": None, "value": value}]}]
        handoff_unchanged(project, lambda: rpc("handoff/apply", body), "refused", "invalid", live=live)

    # All five allow-listed classes round-trip through a real settings apply/revert.
    for event in (
        'Object(InputEventKey,"physical_keycode":65)',
        'Object(InputEventMouseButton,"button_index":1,"position":Vector2(2,3))',
        'Object(InputEventJoypadButton,"button_index":0,"pressure":0.25)',
        'Object(InputEventJoypadMotion,"axis":1,"axis_value":0.5)',
        'Object(InputEventScreenTouch,"index":1,"position":Vector2(4,5))',
    ):
        before = protocol_snapshot(project)
        body = request()
        body["changes"] = [{"op": "change", "path": "res://project.godot", "settings": [
            {"key": "input/rah_round_three", "origin": None,
             "value": '{"deadzone":0.5,"events":[' + event + ']}'}]}]
        result = apply(body)
        setting = hooks.get_setting("input/rah_round_three")
        handoff_require(event.split("(")[1].split(",")[0] in setting.get("text", ""),
                        "input class was not installed")
        revert(result)
        handoff_require(protocol_snapshot(project) == before, "input class revert bytes differ")

    # Source-only changes must inspect the person's effective import metadata too.
    import_file = project / "art/dot.png.import"
    original_import = import_file.read_bytes()
    try:
        for metadata in (
            b'[remap]\nimporter="csv_translation"\n',
            b'[remap]\nimporter="texture"\n[params]\nsave_to_file/enabled=1\n',
            b'[remap]\nimporter="texture"\n[params]\nimport_script/path=1\n',
        ):
            import_file.write_bytes(metadata)
            body = request()
            entry(body, "art/dot.png", (project / "art/dot.png").read_bytes() + b"\0")
            handoff_unchanged(project, lambda: rpc("handoff/apply", body), "refused", "unsupported", live=live)
    finally:
        import_file.write_bytes(original_import)
    # A handed-off .import edited during finishing must never silently become after.
    body = request()
    entry(body, "art/dot.png.import", original_import + b"\n; handed-off metadata\n")
    person_import = original_import.replace(b"mipmaps/generate=false", b"mipmaps/generate=true")
    handoff_require(person_import != original_import, "import fixture has no mipmap parameter")
    hooks.edit_after_write("res://art/dot.png.import", person_import.decode(), "file")
    changed_import = rpc("handoff/apply", body)
    handoff_require(changed_import.get("status") == "applied_with_warnings"
                    and handoff_warning(changed_import, "overwritten_during_apply"),
                    "import rewrite was silently accepted")
    handoff_unchanged(project, lambda: rpc("handoff/revert", {"restore_id": changed_import["restore_id"]}),
                      "refused", "conflict", live=live)
    handoff_require(rpc("handoff/revert", {"restore_id": changed_import["restore_id"], "force": True}).get("status") == "reverted",
                    "import metadata force restore failed")
    handoff_require(import_file.read_bytes() == original_import, "import metadata restore bytes differ")

    help_state = hooks.open_help()
    handoff_require(help_state.get("tabs_known") is True, "help page broke file-tab mapping")
    # Existing open clean script tabs must refuse removal before any bytes change.
    script_file = project / "rah-round-three-open.gd"
    setup_script = request()
    entry(setup_script, script_file.name, b"extends Node\n")
    apply(setup_script)
    script_path = "res://" + script_file.name
    hooks.open_script(script_path)
    body = request()
    entry(body, script_file.name)
    if (project / (script_file.name + ".uid")).exists():
        entry(body, script_file.name + ".uid")
    handoff_unchanged(project, lambda: rpc("handoff/apply", body), "refused", "open_script", live=live)

    if rah:
        scene = "res://main.tscn"
        hooks.open_scene(scene)
        before = protocol_snapshot(project)
        body = request()
        entry(body, "main.tscn", (project / "main.tscn").read_bytes() + b"\n; late scene\n")
        hooks.edit_after_write(scene, kind="scene")
        result = rpc("handoff/apply", body)
        handoff_require(result.get("status") == "applied_with_warnings" and handoff_warning(result, "stale_tab"),
                        "late scene warning absent")
        # A second check must still see the unsaved scene, not just changed disk bytes.
        check = request()
        entry(check, "main.tscn", (project / "main.tscn").read_bytes() + b"\n; next edit\n")
        handoff_unchanged(project, lambda: rpc("handoff/check", check), "refused", "unsaved", live=live)
        hooks.close_scene(scene)
        revert(result)
        after = protocol_snapshot(project)
        handoff_require(after == before, "late scene revert differs")

    # Restart restores editor tabs; the pending-outcome scenario requires the main
    # scene closed in stock, where every open-scene write must refuse.
    hooks.close_scene("res://main.tscn")
    # A newly tool-enabled script must suppress a clean scene reload, including when
    # @tool follows another annotation on the same line. Its root remains the old one.
    tool_script = "rah_round_three_tool.gd"
    tool_scene = "rah-round-three-tool.tscn"
    setup = request()
    entry(setup, tool_script, b"extends Node\n")
    scene_bytes = ('[gd_scene load_steps=2 format=3]\n'
                   '[ext_resource type="Script" path="res://' + tool_script + '" id="1"]\n'
                   '[node name="ToolGuard" type="Node"]\nscript=ExtResource("1")\n').encode()
    entry(setup, tool_scene, scene_bytes)
    created_tool = apply(setup)
    if rah:
        hooks.open_scene("res://" + tool_scene)
    body = request()
    entry(body, tool_script, b'@icon("res://art/dot.png") @tool\nextends Node\n')
    if rah:
        entry(body, tool_scene, scene_bytes + b'editor_description="new scene"\n')
    guarded = rpc("handoff/apply", body)
    handoff_require(guarded.get("status") == "applied_with_warnings"
                    and handoff_warning(guarded, "restart_recommended"), "tool-script restart warning absent")
    if rah:
        state = hooks.open_scene("res://" + tool_scene)
        handoff_require(state.get("properties", {}).get(".", {}).get("editor_description") == "",
                        "tool-dependent scene was reloaded")
        hooks.close_scene("res://" + tool_scene)
    revert(guarded)
    revert(created_tool)

    # A fresh isolated sandbox delta exercises unknown -> not_applied -> retry.
    handoff_pending_probe(project, bridge_file, call, live)
    for status in (401, 413, 503):
        handoff_pending_probe(project, bridge_file, call, live, http_status=status)
    scene_file = project / "main.tscn"
    saved_scene = scene_file.read_bytes()
    try:
        scene_file.write_bytes(saved_scene + b"\n; pending refusal conflict\n")
        handoff_pending_probe(project, bridge_file, call, live, accepted_refusal=True)
    finally:
        scene_file.write_bytes(saved_scene)
    hooks.delay_apply(45000, "scan")
    hooks.edit_after_write("res://rah-round-three-scan.txt", "person save", "file")
    call("rah_test_write", {"path": "res://rah-round-three-scan.txt", "text": "handoff"})
    before = protocol_snapshot(project)
    prepared = call("handoff_prepare").get("changes")
    handoff_require(prepared, "scan fixture has no changes")
    origin_file = workspace.parent / "state/origin.json"
    origin_before = origin_file.read_bytes()
    pending = call("handoff_apply")
    # Prepare now reconciles pending operations too; while finishing it returns
    # that outcome rather than a second diff. Observe the persisted origin itself.
    preparing = call("handoff_prepare")
    handoff_require(preparing.get("status") == "finishing"
                    and preparing.get("handoff_id") == pending.get("handoff_id")
                    and origin_file.read_bytes() == origin_before, "scan advanced origin early")
    final = handoff_finish_pending(call, rpc, pending)
    handoff_require(not call("handoff_prepare").get("changes"), "scan did not advance final origin")
    handoff_require((project / "rah-round-three-scan.txt").read_bytes() == b"person save", "scan lost person save")
    reverted = rpc("handoff/revert", {"restore_id": final["restore_id"], "force": True})
    handoff_require(reverted.get("status") == "reverted" and protocol_snapshot(project) == before,
                    "scan revert bytes differ")


def handoff_slow_sender(project, discovery, limit=60):
    """Keep bytes available across the absolute request deadline, without completing JSON."""
    before = protocol_snapshot(project)
    # Hello has a 4 KiB cap. Use an authenticated, deliberately incomplete check
    # body so continuous traffic can outlast the deadline without hitting a cap.
    handoff_http(discovery, "hello")
    start = time.monotonic()
    closed = False
    sent = 0
    try:
        with socket.create_connection(("127.0.0.1", discovery["port"]), timeout=5) as peer:
            peer.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            peer.settimeout(0.001)
            peer.sendall(("POST /v1/handoff/check HTTP/1.1\r\nHost: 127.0.0.1:" + str(discovery["port"])
                          + "\r\nAuthorization: Bearer " + discovery["token"]
                          + "\r\nContent-Type: application/json\r\nContent-Length: 33554432\r\n\r\n{").encode())
            while time.monotonic() - start < limit + 5:
                try:
                    peer.sendall(b" " * 64)
                    sent += 1
                    data = peer.recv(4096)
                    if not data:
                        closed = True
                        break
                except socket.timeout:
                    continue
                except (ConnectionResetError, BrokenPipeError, ConnectionAbortedError):
                    closed = True
                    break
        elapsed = time.monotonic() - start
        handoff_require(closed and limit - 2 <= elapsed <= limit + 5 and 100 < sent < 33554431 // 64,
                        "slow sender escaped absolute deadline")
    finally:
        handoff_require(protocol_snapshot(project) == before, "slow sender changed project")


def handoff_clean(cfg, root):
    """Exercise the real launcher cleanup states without changing the gate count."""
    print("[handoff] round five: clean-protected-workspaces", flush=True)
    env = isolated_env(root / "user")
    workspaces = root / "data" / "workspaces" / "fixture"
    reasons = {"unhanded": "transactions after the last applied handoff",
               "transaction": "pending transaction", "outcome": "pending handoff outcome",
               "outcome-temp": "pending handoff outcome", "outcome-aside": "pending handoff outcome"}
    for name in ("idle", *reasons):
        folder = workspaces / name
        (folder / "state/transactions").mkdir(parents=True)
        (folder / "last-used").write_text("1", encoding="utf-8")
        (folder / "last-transaction").write_text("2", encoding="utf-8")
        (folder / "last-handoff").write_text("1" if name == "unhanded" else "3", encoding="utf-8")
        pending = {"transaction": "transactions/pending.json", "outcome": "pending-handoff.json",
                   "outcome-temp": "pending-handoff.json.tmp", "outcome-aside": "pending-handoff.json.rah-old-probe"}.get(name)
        if pending:
            (folder / "state" / pending).write_text("{}", encoding="utf-8")
    all_before = protocol_snapshot(workspaces)

    def clean(*options):
        code, output = run_bounded([str(cfg.work / "rah/rah.exe"), "clean", "--older-than", "0",
                                    "--data-root", str(root / "data"), *options], REPO, env, 30)
        handoff_require(code == 0, "launcher clean failed")
        return output

    clean("--dry-run")
    handoff_require(protocol_snapshot(workspaces) == all_before, "clean dry run changed workspaces")
    clean()
    handoff_require(not (workspaces / "idle").exists() and all((workspaces / n).is_dir() for n in reasons),
                    "ordinary clean removed a protected workspace or retained idle workspace")
    protected = protocol_snapshot(workspaces)
    output = clean("--force", "--dry-run")
    handoff_require(protocol_snapshot(workspaces) == protected, "forced clean dry run changed workspaces")
    for name, reason in reasons.items():
        handoff_require(any("fixture/" + name + ": " + reason + " (--force overrides protection)" in line
                            for line in output.splitlines()), "forced clean dry run omitted protection reason")
    output = clean("--force")
    for name, reason in reasons.items():
        handoff_require(not (workspaces / name).exists(), "forced clean retained protected workspace")
        handoff_require(any("fixture/" + name + ": " + reason + " (--force overrides protection)" in line
                            for line in output.splitlines()), "forced clean omitted protection reason")


def handoff_restored_sidecars(project, rpc, version, store):
    """Protect personal sidecars where revert restores or overwrites an asset."""
    print("[handoff] round seven: restored-path personal sidecars", flush=True)
    cases = [(op, suffix, ".txt") for op in ("delete", "move", "change")
             for suffix in (".import", ".uid")]
    cases += [(op, ".import", ".png") for op in ("delete", "move")]
    for op, suffix, extension in cases:
        # Text assets leave sidecars absent after apply; PNGs also exercise
        # real importer scans when restoring deleted assets and move sources.
        asset = project / ("rah-seven-" + op + extension)
        destination = project / ("rah-seven-moved" + extension)
        side = project / (asset.name + suffix)
        before = protocol_snapshot(project)
        original = ((REPO / "tests/fixtures/read_surface/art/dot.png").read_bytes()
                    if extension == ".png" else b"original\r\n")
        replacement = b"replacement\n"
        asset.write_bytes(original)
        path = "res://" + (destination.name if op == "move" else asset.name)
        body = {"handoff_id": "gate-" + secrets.token_hex(12), "version_info": version,
                "changes": [{"path": path, "op": op,
                             "origin_sha256": hashlib.sha256(original).hexdigest(),
                             "new_sha256": None, "size": 0}]}
        row = body["changes"][0]
        if op != "delete":
            data = original if op == "move" else replacement
            row.update(new_sha256=handoff_stage(rpc, body["handoff_id"], path, data), size=len(data))
        if op == "move":
            row["from"] = "res://" + asset.name
        applied = rpc("handoff/apply", body)
        handoff_require(applied.get("status") in ("applied", "applied_with_warnings")
                        and applied.get("restore_id"), "restored-sidecar setup apply failed")
        handoff_require(not side.exists(), "restored-sidecar setup already has sidecar")
        personal = b'[remap]\nimporter="keep"\n; personal settings\n' if suffix == ".import" else b"uid://b1234567\n"
        side.write_bytes(personal)
        personal_state = protocol_snapshot(project)
        request = {"restore_id": applied["restore_id"]}
        refused = handoff_unchanged(project, lambda: rpc("handoff/revert", request), "refused", "conflict")
        handoff_require(any(r.get("reason") == "conflict" and r.get("detail") == "sidecar_changed"
                            and r.get("path") == "res://" + side.name for r in refused.get("refused", [])),
                        "restored-sidecar refusal missing")
        forced = rpc("handoff/revert", {**request, "force": True})
        handoff_require(forced.get("status") == "reverted" and forced.get("pre_revert_restore_id"),
                        "restored-sidecar forced revert failed")
        pre = store / forced["pre_revert_restore_id"]
        saved = pre / "files" / side.name
        handoff_require(saved.is_file() and saved.read_bytes() == personal,
                        "restored-sidecar pre-revert backup differs")
        manifest = json.loads((pre / "manifest.json").read_bytes())
        handoff_require(any(e.get("path") == "res://" + side.name
                            and e.get("before_sha256") == hashlib.sha256(personal).hexdigest()
                            for e in manifest.get("files", [])), "restored-sidecar backup hash missing")
        handoff_require(any(w.get("code") == "sidecar_changed" and w.get("path") == "res://" + side.name
                            for w in forced.get("warnings", [])), "restored-sidecar force warning missing")
        handoff_require(asset.read_bytes() == original and not destination.exists(),
                        "restored-sidecar forced asset restore differs")
        recovered = rpc("handoff/revert", {"restore_id": forced["pre_revert_restore_id"]})
        handoff_require(recovered.get("status") == "reverted" and protocol_snapshot(project) == personal_state,
                        "restored-sidecar backup recovery differs: " + op + " " + extension + suffix)
        if extension == ".png":
            # Notify the editor before removing imported fixtures; a raw unlink
            # can race a queued import of the recovered move destination.
            cleanup = {"handoff_id": "gate-clean-" + secrets.token_hex(12), "version_info": version, "changes": []}
            for fixture in (asset, destination, side, project / (destination.name + ".import")):
                if fixture.is_file():
                    cleanup["changes"].append({"op": "delete", "path": "res://" + fixture.name,
                                               "origin_sha256": hashlib.sha256(fixture.read_bytes()).hexdigest(),
                                               "new_sha256": None, "size": 0})
            cleaned = rpc("handoff/apply", cleanup)
            handoff_require(cleaned.get("status") in ("applied", "applied_with_warnings"),
                            "restored-sidecar imported fixture cleanup failed")
        else:
            for fixture in (asset, destination, side):
                fixture.unlink(missing_ok=True)
        handoff_require(protocol_snapshot(project) == before, "restored-sidecar cleanup differs")


def handoff_round_five(project, bridge, bridge_file, restart_person):
    """Normal-path revert safety, including personal sidecars and editor restart."""
    def rpc(endpoint, body=None):
        code, data = bridge(endpoint, body)
        handoff_require(code == 200 and isinstance(data, dict) and not data.get("error"),
                        "round five bridge request failed")
        return data

    version = rpc("hello")["version_info"]
    discovery = json.loads(bridge_file.read_bytes())
    store = bridge_file.parent / "restore" / discovery["project_id"]

    handoff_restored_sidecars(project, rpc, version, store)

    def apply(name, data, source=None):
        path = "res://" + name
        old = project / (source or name)
        body = {"handoff_id": "gate-" + secrets.token_hex(12), "version_info": version, "changes": [{
            "path": path, "op": "move" if source else "change" if old.exists() else "add",
            "origin_sha256": hashlib.sha256(old.read_bytes()).hexdigest() if old.exists() else None,
            "new_sha256": None,
            "size": len(data)}]}
        change = body["changes"][0]
        change["new_sha256"] = handoff_stage(rpc, body["handoff_id"], path, data)
        if source:
            change["from"] = "res://" + source
        result = rpc("handoff/apply", body)
        handoff_require(result.get("status") in ("applied", "applied_with_warnings") and result.get("restore_id"),
                        "round five setup apply failed")
        return result

    def revert(result, force=False):
        return rpc("handoff/revert", {"restore_id": result["restore_id"], "force": force})

    print("[handoff] round five: person-created-and-changed-sidecars", flush=True)
    for source in (None, "rah-five-source.txt"):
        for suffix, preexisting in ((".uid", False), (".import", False), (".uid", True), (".import", True)):
            if source:
                (project / source).write_bytes(b"source\n")
            name = "rah-five-%s-%s-%s.txt" % ("move" if source else "add", suffix[1:],
                                               "existing" if preexisting else "new")
            side = project / (name + suffix)
            original_side = b'uid://b7654321\n' if suffix == ".uid" else b'[remap]\nimporter="keep"\n; before apply\n'
            if preexisting:
                side.write_bytes(original_side)
            before = protocol_snapshot(project)
            result = apply(name, b"source\n", source)
            handoff_require(side.exists() == preexisting, "personal sidecar pre-state differs")
            personal = b'uid://b1234567\n' if suffix == ".uid" else b'[remap]\nimporter="keep"\n; personal\n'
            side.write_bytes(personal)
            refused = handoff_unchanged(project, lambda: revert(result), "refused", "conflict")
            handoff_require(any(r.get("path") == "res://" + side.name and r.get("detail") == "sidecar_changed"
                                for r in refused.get("refused", [])), "personal sidecar refusal missing")
            forced = revert(result, True)
            handoff_require(forced.get("status") == "reverted" and forced.get("pre_revert_restore_id"),
                            "forced sidecar revert failed")
            pre = store / forced["pre_revert_restore_id"]
            handoff_require((pre / "files" / side.name).read_bytes() == personal,
                            "forced revert lost personal sidecar backup")
            handoff_require(any(w.get("code") == "sidecar_changed" and w.get("path") == "res://" + side.name
                                for w in forced.get("warnings", [])), "forced sidecar result missing")
            handoff_require(not (project / name).exists(), "forced revert retained added asset")
            # Reverting the backup must recover the asset and its sidecar together.
            recovered = revert({"restore_id": forced["pre_revert_restore_id"]})
            handoff_require(recovered.get("status") == "reverted" and side.read_bytes() == personal
                            and (project / name).read_bytes() == b"source\n", "personal sidecar recovery differs")
            (project / name).unlink()
            if preexisting:
                side.write_bytes(original_side)
            elif side.exists():
                side.unlink()
            if source:
                (project / source).write_bytes(b"source\n")
            after = protocol_snapshot(project)
            differences = sorted(p for p in before.keys() | after.keys() if before.get(p) != after.get(p))
            handoff_require(not differences, "personal sidecar cleanup differs (" + name + "): " + ", ".join(differences))
            if preexisting:
                # Do not leave an orphan from this completed probe for a later
                # editor scan to remove while another probe snapshots the project.
                side.unlink()

    # An actual editor-generated UID must also protect personal edits.
    name = "rah_five_generated.gd"
    result = apply(name, b"extends Node\n")
    side = project / (name + ".uid")
    handoff_require(side.is_file(), "generated sidecar absent")
    saved = json.loads((store / result["restore_id"] / "manifest.json").read_bytes())
    handoff_require(any(g.get("path") == "res://" + side.name and g.get("sha256") ==
                        hashlib.sha256(side.read_bytes()).hexdigest() for g in saved.get("generated", [])),
                    "generated sidecar was not journaled")
    personal = side.read_bytes() + b"\n"
    side.write_bytes(personal)
    refused = handoff_unchanged(project, lambda: revert(result), "refused", "conflict")
    handoff_require(any(r.get("path") == "res://" + side.name and r.get("detail") == "sidecar_changed"
                        for r in refused.get("refused", [])), "changed generated sidecar refusal missing")
    forced = revert(result, True)
    handoff_require(forced.get("status") == "reverted" and
                    (store / forced["pre_revert_restore_id"] / "files" / side.name).read_bytes() == personal,
                    "changed generated sidecar backup differs")
    handoff_require(any(w.get("code") == "sidecar_changed" and w.get("path") == "res://" + side.name
                        for w in forced.get("warnings", [])), "changed generated sidecar result missing")

    print("[handoff] round five: completed-apply-restart-exact-revert", flush=True)
    name = "rah-five-restart.bin"
    (project / name).write_bytes(b"original\r\n\x00bytes\xff")
    before = protocol_snapshot(project)
    result = apply(name, b"replacement\n")
    restart_person()
    handoff_require(revert(result).get("status") == "reverted" and protocol_snapshot(project) == before,
                    "completed apply restart revert differs")

    print("[handoff] round five: overlapping-handoffs", flush=True)
    older = apply(name, b"older\n")
    newer = apply(name, b"newer\n")
    handoff_unchanged(project, lambda: revert(older), "refused", "conflict")
    handoff_require(revert(newer).get("status") == "reverted" and (project / name).read_bytes() == b"older\n",
                    "newer handoff revert differs")
    handoff_require(revert(older).get("status") == "reverted" and protocol_snapshot(project) == before,
                    "older handoff revert differs")


def handoff_round_four(project, workspace, call, bridge, bridge_file, restart_person, kill_person, refresh_bridge):
    """Round-four regressions; every destructive probe compares the full project."""
    def rpc(endpoint, body=None):
        code, data = bridge(endpoint, body)
        handoff_require(code == 200 and isinstance(data, dict) and not data.get("error"),
                        "round four bridge request failed")
        return data

    hooks = HandoffTestHooks(rpc)
    version = rpc("hello")["version_info"]
    key = "application/config/description"
    live = lambda: hooks.get_setting(key)
    discovery = json.loads(bridge_file.read_bytes())
    store = bridge_file.parent / "restore" / discovery["project_id"]

    def request():
        return {"handoff_id": "gate-" + secrets.token_hex(12), "version_info": version, "changes": []}

    def entry(body, name, data=None):
        target, path = project / name, "res://" + name
        body["changes"].append({"path": path,
            "op": "delete" if data is None else "change" if target.exists() else "add",
            "origin_sha256": hashlib.sha256(target.read_bytes()).hexdigest() if target.exists() else None,
            "new_sha256": handoff_stage(rpc, body["handoff_id"], path, data) if data is not None else None,
            "size": len(data) if data is not None else 0})

    def settings(body, value):
        body["changes"].append({"op": "change", "path": "res://project.godot", "settings": [
            {"key": key, "origin": live()["text"], "value": value}]})

    def apply(body):
        before = protocol_snapshot(project)
        result = rpc("handoff/apply", body)
        if result.get("status") not in ("applied", "applied_with_warnings"):
            handoff_require(protocol_snapshot(project) == before, "failed setup changed project")
        handoff_require(result.get("status") in ("applied", "applied_with_warnings") and result.get("restore_id"),
                        "round four setup apply failed")
        return result

    def revert(result, before):
        answer = rpc("handoff/revert", {"restore_id": result["restore_id"]})
        handoff_require(answer.get("status") == "reverted", "round four revert failed")
        handoff_require(protocol_snapshot(project) == before, "round four revert bytes differ")

    def manifests():
        rows = []
        for path in store.glob("*/manifest.json"):
            try:
                rows.append((path, json.loads(path.read_text(encoding="utf-8"))))
            except (FileNotFoundError, PermissionError, json.JSONDecodeError):
                # A live poll can overlap atomic manifest replacement. The bounded
                # caller still requires its specific point to become readable.
                continue
        return rows

    def point(body):
        rows = [p for p in rpc("handoff/list").get("restore_points", [])
                if p.get("handoff_id") == body["handoff_id"]]
        handoff_require(len(rows) == 1, "round four recovery point missing")
        return rows[0]

    def named(name):
        print("[handoff] round four: " + name, flush=True)

    named("pre-existing-sidecars")
    # Orphan sidecars are person-owned, even when the matching asset is newly added.
    for suffix in (".uid", ".import"):
        name = "rah-four-orphan.txt"
        side = project / (name + suffix)
        side_bytes = b'uid://b1234567\n' if suffix == ".uid" else b'[remap]\nimporter="keep"\n; person-owned\n'
        side.write_bytes(side_bytes)
        before = protocol_snapshot(project)
        body = request()
        entry(body, name, b"new asset\n")
        result = apply(body)
        handoff_require(side.read_bytes() == side_bytes, "pre-existing sidecar overwritten")
        revert(result, before)

    named("changed-during-apply")
    names = ("rah-four-first.txt", "rah-four-second.txt")
    for name in names:
        (project / name).write_bytes(b"before\n")
    before = protocol_snapshot(project)
    body = request()
    for name in names:
        entry(body, name, b"after\n")
    hooks.write_before_replace("res://" + names[1], "concurrent save\n")
    try:
        result = rpc("handoff/apply", body)
    finally:
        expected = dict(before)
        expected[names[1]] = hashlib.sha256(b"concurrent save\n").hexdigest()
        handoff_require(protocol_snapshot(project) == expected, "concurrent save or unrelated bytes lost")
    handoff_require(result.get("status") == "refused" and any(
        r.get("reason") == "changed_during_apply" for r in result.get("refused", [])),
        "concurrent replacement not refused")
    (project / names[1]).write_bytes(b"before\n")

    named("short-write-rollback")
    for aside in (False, True):
        hooks.force_aside(aside)
        try:
            body = request()
            for name in names:
                entry(body, name, b"after\n")
            hooks.corrupt_next_write(2)
            failed = handoff_unchanged(project, lambda: rpc("handoff/apply", body), "failed", live=live)
            handoff_require(failed.get("rollback", {}).get("complete") is True,
                            "short write rollback incomplete")
        finally:
            hooks.force_aside(False)

    named("relative-dependencies")
    # Valid relative expressions must protect a resource even without res:// text.
    asset = "rah-four-dependency.tres"
    setup = request()
    entry(setup, asset, b'[gd_resource type="Resource" format=3]\n[resource]\n')
    apply(setup)
    script = project / "rah-four-relative.gd"
    for expression in ('const ITEM = preload("rah-four-dependency.tres")',
                       'func item():\n\treturn load("rah-four-dependency.tres")'):
        setup = request()
        entry(setup, script.name, ("extends Node\n" + expression + "\n").encode())
        apply(setup)
        body = request()
        entry(body, asset)
        handoff_unchanged(project, lambda: rpc("handoff/apply", body), "refused", "dependent", live=live)
        # Keep the script for the next variant but remove its dependency first.
        clean = request()
        entry(clean, script.name, b"extends Node\n")
        apply(clean)
    base = "rah_four_base.gd"
    setup = request()
    entry(setup, base, b"extends Node\n")
    entry(setup, script.name, b'extends "rah_four_base.gd"\n')
    apply(setup)
    body = request()
    entry(body, base)
    if (project / (base + ".uid")).exists():
        entry(body, base + ".uid")
    handoff_unchanged(project, lambda: rpc("handoff/apply", body), "refused", "dependent", live=live)
    if os.name == "nt":
        setup = request()
        entry(setup, script.name, b'extends Node\nconst ITEM = preload("RAH-FOUR-DEPENDENCY.TRES")\n')
        apply(setup)
        body = request()
        entry(body, asset)
        handoff_unchanged(project, lambda: rpc("handoff/apply", body), "refused", "dependent", live=live)

    named("effective-main-scene")
    hooks.close_scene("res://main.tscn")
    body = request()
    entry(body, "main.tscn")
    if (project / "main.tscn.uid").exists():
        entry(body, "main.tscn.uid")
    settings(body, '"unrelated setting"')
    handoff_unchanged(project, lambda: rpc("handoff/apply", body), "refused", "dependent", live=live)

    named("quoted-resource-text")
    before = protocol_snapshot(project)
    body = request()
    settings(body, json.dumps('Resource( SubResource( ExtResource( "quoted"'))
    result = apply(body)
    handoff_require(live().get("value") == 'Resource( SubResource( ExtResource( "quoted"',
                    "quoted resource text changed")
    revert(result, before)
    # The sandbox parser must accept the same harmless string too.
    original = call("handoff_prepare").get("changes")
    call("settings_set", {"key": key, "value": 'Resource( SubResource( ExtResource('})
    call("settings_set", {"key": key, "value": live()["value"]})
    handoff_require(call("handoff_prepare").get("changes") == original, "quoted input changed sandbox baseline")

    named("outcome-store-failure")
    body = request()
    entry(body, names[0], b"should not be written\n")
    body["changes"][0]["origin_sha256"] = "0" * 64
    hooks.fail_outcome_store()
    handoff_unchanged(project, lambda: rpc("handoff/apply", body), "failed", live=live)

    named("legacy-format-two")
    before = protocol_snapshot(project)
    body = request()
    entry(body, names[0], b"legacy after\n")
    result = apply(body)
    manifest_file = store / result["restore_id"] / "manifest.json"
    manifest = json.loads(manifest_file.read_text(encoding="utf-8"))
    manifest["format"] = 2
    for field in ("instance_id", "phase", "sidecar_survivors"):
        manifest.pop(field, None)
    for saved_entry in manifest["files"]:
        saved_entry.pop("sidecars_before", None)
    manifest_file.write_text(json.dumps(manifest), encoding="utf-8")
    revert(result, before)

    named("csv-default-importer-revert")
    # The safe keep-import sidecar is an added file; reverting it would enable CSV translation.
    csv = project / "rah-four.csv"
    csv.write_bytes(b"keys,en\nhello,Hello\n")
    side = project / "rah-four.csv.import"
    body = request()
    entry(body, side.name, b'[remap]\nimporter="keep"\n')
    result = apply(body)
    handoff_unchanged(project, lambda: rpc("handoff/revert", {"restore_id": result["restore_id"]}),
                      "refused", "unsupported", live=live)
    # Keep this refused fixture in the baseline: removing the sidecar while the
    # editor still tracks the asset can schedule its default importer.

    named("finishing-sidecar-recovery")
    before = protocol_snapshot(project)
    # Retain neutral hashes in the excluded cache for diagnosing interrupted-import
    # differences when a caller uses --keep; no machine paths enter the record.
    (project / ".godot/rah-four-before.json").write_text(json.dumps(before), encoding="utf-8")
    body = request()
    name = "rah_four_generated.gd"
    entry(body, name, b"extends Node\n")
    hooks.delay_apply(45000, "scan")
    with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(rpc, "handoff/apply", body)
        deadline = time.monotonic() + 30
        found = None
        while time.monotonic() < deadline:
            matches = [m for _, m in manifests() if m.get("handoff_id") == body["handoff_id"]]
            if matches and (project / (name + ".uid")).is_file() and matches[0].get("phase") != "final":
                found = matches[0]
                break
            time.sleep(0.1)
        handoff_require(found is not None, "finishing sidecar window not reached")
        kill_person()
        try:
            future.result(timeout=15)
        except (OSError, http.client.HTTPException):
            pass
        else:
            raise HandoffFailure("finishing crash did not disconnect")
    # Also cover the interruption between sidecar creation and its journal write.
    # The editor is dead; retain the pre-write existence inventory and remove only
    # the late generated list before recovery recomputes it.
    # The kill waits for the console wrapper; the editor child can still hold the manifest open
    # while it is torn down, and manifests() skips a file it cannot read yet, so read it again.
    deadline = time.monotonic() + 10
    while True:
        interrupted = [(p, m) for p, m in manifests() if m.get("handoff_id") == body["handoff_id"]]
        if len(interrupted) == 1 or time.monotonic() >= deadline:
            break
        time.sleep(0.2)
    handoff_require(len(interrupted) == 1, "finishing manifest missing")
    manifest_file, manifest = interrupted[0]
    manifest["generated"] = []
    manifest_file.write_text(json.dumps(manifest), encoding="utf-8")
    restart_person()
    hooks.close_scene("res://main.tscn")
    row = point(body)
    handoff_require(row.get("state") == "complete" and row.get("status") == "applied_with_warnings"
                    and handoff_warning(row, "interrupted"), "finishing crash not recovered")
    after = protocol_snapshot(project)
    handoff_require(set(after) - set(before) == {name, name + ".uid"}
                    and all(after.get(p) == value for p, value in before.items()),
                    "finishing crash changed unrelated bytes")
    revert(row, before)

    named("in-process-reenable")
    before = protocol_snapshot(project)
    old = json.loads(bridge_file.read_bytes())
    body = request()
    entry(body, names[0], b"reenable\n")
    hooks.reenable_plugin()
    try:
        rpc("handoff/apply", body)
    except (OSError, http.client.HTTPException):
        pass
    refresh_bridge(old)
    row = point(body)
    handoff_require(row.get("state") in ("complete", "incomplete"), "reenable stranded finishing point")
    expected = dict(before)
    expected[names[0]] = hashlib.sha256(b"reenable\n").hexdigest()
    handoff_require(protocol_snapshot(project) == expected, "reenable changed unrelated bytes")
    revert(row, before)

    named("forced-settings-interruption")
    original_bytes = (project / "project.godot").read_bytes()
    original_text = live()["text"]
    before = protocol_snapshot(project)
    body = request()
    settings(body, '"first force value"')
    first = apply(body)
    body = request()
    settings(body, '"second force value"')
    apply(body)
    second = protocol_snapshot(project)
    hooks.crash_after_actions(1)
    try:
        rpc("handoff/revert", {"restore_id": first["restore_id"], "force": True})
    except (OSError, http.client.HTTPException):
        pass
    else:
        raise HandoffFailure("forced settings crash did not disconnect")
    handoff_require(protocol_snapshot(project) == before, "settings crash did not restore exact bytes")
    backups = [m for _, m in manifests() if m.get("pre_revert_of") == first["restore_id"]]
    handoff_require(len(backups) == 1 and any(e.get("kind") == "settings_file"
        and e.get("after_sha256") == before["project.godot"] for e in backups[0].get("files", [])),
        "pre-revert settings hash not sealed")
    restart_person()
    hooks.close_scene("res://main.tscn")
    revert(backups[0], second)
    body = request()
    settings(body, original_text)
    apply(body)
    (project / "project.godot").write_bytes(original_bytes)
    handoff_require(protocol_snapshot(project) == before, "forced settings cleanup differs")

    named("lost-revert-reconciliation")
    prepared = call("handoff_prepare").get("changes")
    handoff_require(prepared, "lost revert fixture has no delta")
    before = protocol_snapshot(project)
    result = call("handoff_apply")
    handoff_require(result.get("status") in ("applied", "applied_with_warnings"), "lost revert setup failed")
    hooks.drop_response("revert")
    call("handoff_revert", {"restore_id": result["restore_id"]})
    status = call("handoff_status")
    handoff_require(protocol_snapshot(project) == before, "lost revert changed project bytes")
    handoff_require(call("handoff_prepare").get("changes") == prepared, "lost revert did not restore origin")
    history = [p for p in status.get("handoffs", []) if p.get("restore_id") == result["restore_id"]]
    handoff_require(len(history) == 1 and history[0].get("reverted") is True,
                    "lost revert did not restore history")
    for _ in range(2):
        handoff_unchanged(project, lambda: call("handoff_revert", {"restore_id": result["restore_id"]}),
                          "reverted", live=live)
        handoff_require(call("handoff_prepare").get("changes") == prepared, "revert reconciliation not idempotent")
    handoff_require(not call("handoff_status").get("reconciliation"), "revert pending record remained")

    named("two-unnamed-unsaved-scenes")
    before = protocol_snapshot(project)
    setup = request()
    # A test-owned tool script creates two unnamed roots with different live-only
    # dependencies. Disk scenes and script text contain neither resource's full path.
    # Its observations and cleanup trigger live in the excluded editor cache.
    script = '''@tool
extends Node
var activated: bool = false
func _ready() -> void:
    set_process(Engine.is_editor_hint())
func make_unnamed() -> void:
    var count: int = 0
    for root: Node in EditorInterface.get_open_scene_roots():
        if not root.has_meta("slot"):
            continue
        root.set_meta("gate_original_path", root.scene_file_path)
        var slot: int = int(root.get_meta("slot"))
        root.set_meta("live_dependency", load("res://" + "rah-four-live-" + str(slot) + ".tres"))
        root.scene_file_path = ""
        count += 1
    EditorInterface.mark_scene_as_unsaved()
    var file: FileAccess = FileAccess.open("res://.godot/rah-four-roots", FileAccess.WRITE)
    file.store_string(str(count))
    file.close()
func _process(_delta: float) -> void:
    if not activated and FileAccess.file_exists("res://.godot/rah-four-activate"):
        activated = true
        make_unnamed()
    if activated and FileAccess.file_exists("res://.godot/rah-four-cleanup"):
        var count: int = 0
        for root: Node in EditorInterface.get_open_scene_roots():
            if root.has_meta("gate_original_path"):
                root.scene_file_path = str(root.get_meta("gate_original_path"))
                count += 1
        set_process(false)
        var file: FileAccess = FileAccess.open("res://.godot/rah-four-clean", FileAccess.WRITE)
        file.store_string(str(count))
        file.close()
'''
    entry(setup, "rah_four_unnamed.gd", script.encode())
    for slot in (1, 2):
        entry(setup, "rah-four-live-" + str(slot) + ".tres", b'[gd_resource type="Resource" format=3]\n[resource]\n')
        scene_text = ('[gd_scene load_steps=2 format=3]\n'
                      '[ext_resource type="Script" path="res://rah_four_unnamed.gd" id="1"]\n'
                      '[node name="Unnamed" type="Node"]\nscript=ExtResource("1")\nmetadata/slot=' + str(slot) + '\n')
        entry(setup, "rah-four-unnamed-" + str(slot) + ".tscn", scene_text.encode())
    created = apply(setup)
    try:
        for slot in (1, 2):
            hooks.open_scene("res://rah-four-unnamed-" + str(slot) + ".tscn")
        (project / ".godot/rah-four-activate").write_text("activate", encoding="utf-8")
        marker = project / ".godot/rah-four-roots"
        deadline = time.monotonic() + 10
        while not marker.is_file() and time.monotonic() < deadline:
            time.sleep(0.1)
        handoff_require(marker.is_file() and marker.read_text() == "2", "two unnamed roots not observed")
        for slot in (1, 2):
            body = request()
            entry(body, "rah-four-live-" + str(slot) + ".tres")
            handoff_unchanged(project, lambda: rpc("handoff/apply", body), "refused", "dependent", live=live)
    finally:
        failed = sys.exc_info()[0] is not None
        (project / ".godot/rah-four-cleanup").write_text("cleanup", encoding="utf-8")
        marker = project / ".godot/rah-four-clean"
        deadline = time.monotonic() + 10
        while not marker.is_file() and time.monotonic() < deadline:
            time.sleep(0.1)
        cleaned = marker.is_file() and marker.read_text() == "2"
        if not failed:
            handoff_require(cleaned, "unnamed scene cleanup timed out")
        if cleaned:
            # Drain the editor's deferred scene-selection callback before closing
            # its root. Closing a just-selected inactive tab in the same frame
            # leaves that callback holding a freed root in the stock editor.
            for slot in (2, 1):
                path = "res://rah-four-unnamed-" + str(slot) + ".tscn"
                hooks.open_scene(path)
                rpc("hello")
                hooks.close_scene(path)
    revert(created, before)
    named("slow-sender-deadline")
    handoff_slow_sender(project, json.loads(bridge_file.read_bytes()))


def handoff_install_quit_helper(project):
    """Test-only normal quit for the editor whose bridge deliberately stays off."""
    addon = project / "addons/rah_gate_quit"
    addon.mkdir(parents=True)
    (addon / "plugin.cfg").write_text('[plugin]\nname="Gate quit"\ndescription="Gate fixture"\n'
                                      'author=""\nversion="1"\nscript="plugin.gd"\n', encoding="utf-8")
    (addon / "plugin.gd").write_text('''@tool
extends EditorPlugin
func _enter_tree() -> void:
    set_process(OS.get_environment("RAH_BRIDGE_TEST") == "1" and OS.get_environment("RAH_STATE_DIR").is_empty())
    if is_processing():
        print("RAH gate ready: ", OS.get_process_id())
func _process(_delta: float) -> void:
    # Quitting during the first scan aborts it ("Scan thread aborted") and can leave a half-done
    # import behind; the quit waits until the editor has finished scanning.
    if EditorInterface.get_resource_filesystem().is_scanning():
        return
    var marker: String = "res://.godot/rah-gate-quit-" + str(OS.get_process_id())
    if FileAccess.file_exists(marker):
        var file: FileAccess = FileAccess.open(marker + ".ack", FileAccess.WRITE)
        file.store_string("quit")
        file.close()
        set_process(false)
        print("RAH gate quit acknowledged")
        get_tree().quit()
''', encoding="utf-8")


def handoff_second_person(exe, project, env, flavor, rpc, notes=None):
    discovery = handoff_bridge_file(project, env)
    original = discovery.read_bytes()
    before = protocol_snapshot(project)
    second_job = ProcessJob()
    second = None
    second_reader = None
    second_output = []
    quit_pid = None
    warning = "another editor already runs the RAH bridge for this project; handoff can't see unsaved edits in this editor"
    try:
        second = second_job.start([str(exe), "--headless", "--editor", "--path", str(project),
            "--audio-driver", "Dummy", "--quit-after", "10000000"], cwd=project, env=env,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

        def read_second():
            for line in second.stdout:
                second_output.append(line.decode("utf-8", "replace"))

        second_reader = threading.Thread(target=read_second, daemon=True)
        second_reader.start()
        deadline = time.monotonic() + 60
        while second.poll() is None and time.monotonic() < deadline:
            handoff_require(discovery.read_bytes() == original, "second editor replaced bridge")
            handoff_require(rpc("hello").get("ready") is True, "first bridge stopped responding")
            ready = re.search(r"RAH gate ready: (\d+)", "".join(second_output))
            if ready and quit_pid is None:
                quit_pid = int(ready[1])
                HandoffTestHooks.request_process_quit(project, quit_pid)
            time.sleep(0.2)
        handoff_require(second.poll() is not None, "second editor did not exit within deadline")
        second_reader.join(timeout=5)
        text = "".join(second_output)
        (discovery.parent / "second-editor.log").write_text(text, encoding="utf-8")
        handoff_require(text.count(warning) == 1, "second editor warning count " + str(text.count(warning)))
        handoff_require("RAH bridge: listening" not in text, "second bridge did not refuse startup")
        text = handoff_exit_output(second.returncode, flavor, quit_pid is not None
                                   and HandoffTestHooks.process_quit_acknowledged(project, quit_pid),
                                   text, handoff_helper_quit_end(text), notes)
        diagnostics = problem_lines(text)
        handoff_require(diagnostics == ["WARNING: " + warning], "second editor diagnostics differ: "
                        + "; ".join(addons_stock_diagnostic(line) for line in diagnostics))
        handoff_require(discovery.read_bytes() == original and rpc("hello").get("ready") is True,
                        "second editor removed first bridge")
    finally:
        second_job.close()
        if second is not None:
            second.wait(timeout=10)
            if second_reader is not None:
                second_reader.join(timeout=10)
            second.stdout.close()
        handoff_require(protocol_snapshot(project) == before, "second editor changed project files")


def handoff_simultaneous_people(exe, source, root, flavor, notes=None):
    """Release both launches from one barrier, sharing project and isolated user data."""
    project = root / "project"
    shutil.copytree(source, project, ignore=shutil.ignore_patterns(".godot"))
    env = isolated_env(root / "user-data")
    env["RAH_BRIDGE_TEST"] = "1"
    before = protocol_snapshot(project)
    discovery = handoff_bridge_file(project, env)
    lock = discovery.with_suffix(".lock")
    jobs, procs, readers = [ProcessJob(), ProcessJob()], [], []
    outputs = [[], []]
    barrier = threading.Barrier(2)
    warning = "another editor already runs the RAH bridge for this project; handoff can't see unsaved edits in this editor"

    def launch(index):
        barrier.wait(timeout=10)
        return jobs[index].start([str(exe), "--headless", "--editor", "--path", str(project),
            "--audio-driver", "Dummy", "--quit-after", "10000000"], cwd=project, env=env,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    def read(index):
        for line in procs[index].stdout:
            outputs[index].append(line.decode("utf-8", "replace"))

    try:
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            futures = [pool.submit(launch, i) for i in range(2)]
            procs = [f.result(timeout=20) for f in futures]
        for i in range(2):
            thread = threading.Thread(target=read, args=(i,), daemon=True)
            thread.start()
            readers.append(thread)
        deadline = time.monotonic() + 45
        stable = 0
        owner = None
        while time.monotonic() < deadline:
            handoff_require(all(p.poll() is None for p in procs), "simultaneous editor exited before settling")
            if discovery.is_file():
                data = json.loads(discovery.read_text(encoding="utf-8"))
                # The Windows console wrapper launches the editor as its child;
                # the discovery PID belongs to that child, not to Popen.pid.
                owners = [i for i in range(2) if "RAH bridge: listening" in "".join(outputs[i])]
                handoff_require(len(owners) <= 1, "simultaneous startup served twice")
                if not owners:
                    time.sleep(0.1)
                    continue
                owner = owners[0]
                code, hello = handoff_http(data, "hello")
                loser = 1 - owner
                if code == 200 and hello.get("ready") and "".join(outputs[loser]).count(warning) == 1:
                    stable += 1
                    if stable >= 3:
                        break
            time.sleep(0.5)
        handoff_require(stable >= 3 and lock.is_dir(), "simultaneous editors did not settle")
        handoff_require(len(list(discovery.parent.glob("bridge-*.lock"))) == 1
                        and len(list(discovery.parent.glob("bridge-*.json"))) == 1,
                        "simultaneous startup has multiple owners")
        # Check the atomic lock's identity, not merely the last discovery writer.
        identities = [json.loads(p.read_text(encoding="utf-8")) for p in lock.glob("*.json")]
        handoff_require(len(identities) == 1 and identities[0].get("pid") == data.get("pid")
                        and identities[0].get("instance_id"),
                        "simultaneous lock ownership differs")
        original = discovery.read_bytes()
        for i in range(2):
            text = "".join(outputs[i])
            handoff_require(text.count("RAH bridge: listening") == (1 if i == owner else 0),
                            "simultaneous startup served twice")
        # Stop the loser normally without a bridge endpoint, retaining positive
        # evidence that the process reached quit before recording E21.
        loser = 1 - owner
        ready = re.search(r"RAH gate ready: (\d+)", "".join(outputs[loser]))
        handoff_require(ready, "loser quit helper not ready")
        loser_pid = int(ready[1])
        HandoffTestHooks.request_process_quit(project, loser_pid)
        loser_code = procs[loser].wait(timeout=30)
        readers[loser].join(timeout=5)
        loser_text = "".join(outputs[loser])
        loser_text = handoff_exit_output(loser_code, flavor,
            HandoffTestHooks.process_quit_acknowledged(project, loser_pid),
            loser_text, handoff_helper_quit_end(loser_text), notes)
        handoff_require(problem_lines(loser_text) == ["WARNING: " + warning],
                        "simultaneous loser diagnostics differ")
        handoff_require(discovery.read_bytes() == original and lock.is_dir(), "loser removed owner's discovery")
        handoff_require(procs[owner].poll() is None and discovery.read_bytes() == original,
                        "simultaneous owner exited early")
        owner_code, owner_ack = handoff_request_quit(data, procs[owner])
        for reader in readers:
            reader.join(timeout=5)
        owner_text = handoff_exit_output(owner_code, flavor, owner_ack,
            "".join(outputs[owner]), handoff_helper_quit_end("".join(outputs[owner])), notes)
        for i, text in enumerate([owner_text if i == owner else loser_text for i in range(2)]):
            expected = [] if i == owner else ["WARNING: " + warning]
            handoff_require(problem_lines(text) == expected,
                            "simultaneous editor diagnostics differ")
        handoff_require(not discovery.exists() and not lock.exists(), "simultaneous ownership not released")
    finally:
        for job in jobs:
            job.close()
        for proc in procs:
            proc.wait(timeout=10)
        for reader in readers:
            reader.join(timeout=10)
        for proc in procs:
            proc.stdout.close()
        handoff_require(protocol_snapshot(project) == before, "simultaneous startup changed project")


def handoff_case(cfg: rah_build.Config, tmp: Path, flavor: str, notes=None) -> list[str]:
    problems = []
    person = client = job = None
    timers = []
    output = []
    reader = None
    stopped = False
    bridge_data = None
    phase = "handoff"
    session_start = 0
    expected_interruption = 0

    def rpc(endpoint, body=None):
        code, data = handoff_http(bridge_data, endpoint, body)
        handoff_require(code == 200 and not data.get("error"), "person control request failed")
        return data

    def stop_person():
        nonlocal stopped
        if person is not None and not stopped:
            handoff_require(person.poll() is None, "person editor exited unexpectedly")
            code, acknowledged = handoff_request_quit(bridge_data, person)
            stopped = True
            reader.join(timeout=10)
            handoff_finish_person(output, session_start, code, flavor, acknowledged, notes, "handoff")

    def start_person(previous_pid=None):
        nonlocal person, reader, bridge_data, stopped, expected_interruption, session_start
        session_start = len(output)
        person = job.start([str(exe), "--headless", "--editor", "--path", str(project),
                            "--audio-driver", "Dummy", "--quit-after", "10000000"],
                           cwd=project, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        stopped = False
        expected_interruption = 0

        def read_output(proc):
            for line in proc.stdout:
                output.append(line.decode("utf-8", "replace"))

        reader = threading.Thread(target=read_output, args=(person,), daemon=True)
        reader.start()
        bridge_data = handoff_wait_bridge(handoff_bridge_file(project, env), person, previous_pid=previous_pid)
        handoff_wait_ready(bridge_data, person)

    def restart_person():
        # OS.kill uses TerminateProcess(..., 0) on Windows 26.3. The caller already
        # verifies a dropped response and the exact persisted done-action count.
        handoff_require(person.wait(timeout=15) == expected_interruption,
                        "editor crashed outside the armed interruption")
        reader.join(timeout=10)
        person.stdout.close()
        # Reuse both the project and user data. Ignore stale discovery until the new pid owns it.
        start_person(previous_pid=bridge_data.get("pid"))

    def restart_completed_person():
        stop_person()
        person.stdout.close()
        start_person(previous_pid=bridge_data.get("pid"))

    def second_person():
        handoff_second_person(exe, project, env, flavor, rpc, notes)

    def kill_person():
        nonlocal job, expected_interruption, stopped
        handoff_require(person.poll() is None, "editor exited before finishing interruption")
        # Terminating a Windows job also prevents assigning a later process to it.
        # Kill the console wrapper and editor child together, then contain restart
        # in a fresh job rather than leaving the child alive or reusing a dead job.
        expected_interruption = 1
        job.close()
        person.wait(timeout=15)
        stopped = True
        job = ProcessJob()
        timers.append(handoff_watchdog(job, 1800))

    def refresh_bridge(old):
        nonlocal bridge_data
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            handoff_require(person.poll() is None, "reenable exited editor")
            try:
                data = json.loads(handoff_bridge_file(project, env).read_text(encoding="utf-8"))
                if data.get("token") != old.get("token"):
                    handoff_require(data.get("pid") == old.get("pid"), "reenable restarted process")
                    bridge_data = data
                    handoff_wait_ready(data, person, timeout=30)
                    return
            except (OSError, ValueError):
                pass
            time.sleep(0.1)
        raise HandoffFailure("reenable did not publish new instance")

    try:
        project = fresh_fixture(tmp, "handoff-" + flavor, "read_surface")
        shutil.copytree(REPO / "bridge/addons/rah_bridge", project / "addons/rah_bridge")
        # Put the acknowledgement boundary in the same stream as diagnostics so
        # pipe-reader scheduling cannot discard buffered pre-quit warnings.
        plugin = project / "addons/rah_bridge/plugin.gd"
        source = plugin.read_text(encoding="utf-8")
        quit_line = "\t\t\tget_tree().quit.call_deferred()"
        handoff_require(source.count(quit_line) == 1, "bridge quit hook differs")
        plugin.write_text(source.replace(quit_line,
            '\t\t\tprint("RAH gate quit acknowledged")\n' + quit_line), encoding="utf-8")
        handoff_install_quit_helper(project)
        (project / "handoff-delete.txt").write_bytes(b"handoff delete\n")
        (project / "handoff-move.txt").write_bytes(b"handoff move\n")
        with (project / "project.godot").open("a", encoding="utf-8") as stream:
            stream.write('\n[editor_plugins]\nenabled=PackedStringArray("res://addons/rah_bridge/plugin.cfg", "res://addons/rah_gate_quit/plugin.cfg")\n')
        env = isolated_env(tmp / (flavor + "-person"))
        env["RAH_BRIDGE_TEST"] = "1"
        exe = cfg.work / flavor / CONSOLE_EXE
        code, version = run_bounded([str(exe), "--headless", "--audio-driver", "Dummy", "--quit-after", "2", "--version"],
                                    project, env, 30)
        handoff_require(code == 0 and version.strip(), "person engine version check failed")
        job = ProcessJob()
        timers.append(handoff_watchdog(job, 1800))
        start_person()
        # The origin is copied from the project, so wait until the person's editor has finished
        # its first scan and import (the bridge reports it) before starting the session.
        client = start_client(cfg, project, tmp / (flavor + "-sandbox"), "gate-handoff-" + flavor,
                              env_overlay={**env, "RAH_TEST_TOOLS": "1"}, test_tools=True)
        timers.append(handoff_watchdog(client.job, 1800))
        initialize(client)
        listing = client.request("tools/list", timeout=60)
        names = {item["name"] for item in listing.get("result", {}).get("tools", [])}
        required = {"handoff_prepare", "handoff_apply", "handoff_revert", "handoff_status",
                    "settings_set", "node_set_property", "rah_test_write", "host_info"}
        handoff_require(required <= names, "required handoff tools missing")

        def call(name, args=None, expected_error=None):
            reply = client.request("tools/call", {"name": name, "arguments": args or {}}, timeout=120)
            result = reply.get("result", {})
            handoff_require(not protocol_has_path(reply, name == "host_info"), "sandbox reply leaks path")
            if expected_error:
                details = protocol_error_details(result)
                handoff_require("error" not in reply and result.get("isError") is True
                                and details.get("code") == expected_error, "sandbox refusal code differs")
                return details
            handoff_require("error" not in reply and not result.get("isError"),
                            "sandbox tool call failed: " + name)
            data = result.get("structuredContent")
            handoff_require(isinstance(data, dict), "sandbox result missing")
            return data

        info = call("host_info")
        workspace = Path(info.get("project", {}).get("path", ""))
        handoff_require(info.get("ready") is True and workspace.is_dir()
                        and inside(workspace, tmp / (flavor + "-sandbox")), "sandbox workspace unavailable")
        def additional_rounds():
            nonlocal phase
            bridge = lambda endpoint, body=None: handoff_http(bridge_data, endpoint, body)
            phase = "round five"
            print("[handoff-" + flavor + "] round five", flush=True)
            handoff_clean(cfg, tmp / (flavor + "-clean"))
            handoff_round_five(project, bridge, handoff_bridge_file(project, env), restart_completed_person)
            phase = "round four"
            print("[handoff-" + flavor + "] round four", flush=True)
            handoff_round_four(project, workspace, call, bridge, handoff_bridge_file(project, env),
                               restart_person, kill_person, refresh_bridge)
            phase = "round two"
            print("[handoff-" + flavor + "] round two", flush=True)
            handoff_round_two(project, workspace, call, bridge, bridge_data,
                              handoff_bridge_file(project, env), flavor == "rah")
            phase = "round three"
            print("[handoff-" + flavor + "] round three", flush=True)
            handoff_round_three(project, workspace, call, bridge, handoff_bridge_file(project, env),
                                flavor == "rah", restart_person, second_person)
            phase = "simultaneous startup"
            print("[handoff-" + flavor + "] simultaneous startup", flush=True)
            handoff_simultaneous_people(exe, project, tmp / (flavor + "-simultaneous"), flavor, notes)
            phase = "handoff"

        handoff_scenario(project, workspace, call,
                         lambda endpoint, body=None, **kw: handoff_http(bridge_data, endpoint, body, **kw),
                         stop_person, flavor == "rah",
                         additional_rounds)
    except HandoffFailure as error:
        problems.append(str(error))
    except PermissionError:
        problems.append("handoff files locked")
    except Exception as error:
        problems.append(phase + " operation failed" + (": " + type(error).__name__ if phase != "handoff" else ""))
    finally:
        for timer, expired in timers:
            timer.cancel()
            timer.join(timeout=15)
            if expired.is_set():
                problems.append("handoff wall-clock timeout")
        if client is not None:
            try:
                if client.close(timeout=15) != 0:
                    problems.append("launcher shutdown failed")
            except Exception:
                problems.append("launcher cleanup failed")
        if job is not None:
            try:
                if person is not None and not stopped and person.poll() is not None:
                    problems.append("person editor exited unexpectedly")
                elif person is not None and not stopped and bridge_data is not None:
                    stop_person()
            except Exception:
                problems.append("person normal shutdown failed")
            try:
                job.close()
                if person is not None and not stopped:
                    person.wait(timeout=10)
            except Exception:
                problems.append("person editor cleanup failed")
        if reader is not None:
            reader.join(timeout=10)
        if person is not None:
            person.stdout.close()
        (tmp / ("handoff-" + flavor + "-person.log")).write_text("".join(output), encoding="utf-8")
        if problem_lines("".join(output)):
            problems.append("person editor logged unexplained errors or warnings")
    return problems


def gate_handoff(cfg: rah_build.Config, tmp: Path) -> None:
    if not (REPO / "bridge/addons/rah_bridge/plugin.cfg").is_file():
        record("handoff", False, "bridge add-on missing")
        return
    if not all((cfg.work / folder / name).is_file() for folder, name in
               (("stock", CONSOLE_EXE), ("rah", CONSOLE_EXE), ("rah", EDITOR_EXE), ("rah", "rah.exe"))):
        record("handoff", False, "required handoff binary missing")
        return
    for flavor in ("stock", "rah"):
        notes = []
        problems = handoff_case(cfg, tmp, flavor, notes)
        if problems == ["handoff files locked"]:
            print(f"[NOTE] handoff-{flavor}: files locked, retrying once", flush=True)
            time.sleep(5)
            problems = handoff_case(cfg, tmp / "retry", flavor, notes)
        # An unknown stock crash alone may retry the whole case on a fresh copy.
        for attempt in range(2):
            if (flavor != "stock" or not problems or not notes or notes[-1] != "unknown"
                    or any(not p.startswith("person editor crash unknown:") for p in problems)):
                break
            notes.clear()
            problems = handoff_case(cfg, tmp / ("unknown-retry-" + str(attempt)), flavor, notes)
        record("handoff-" + flavor, not problems, "; ".join(problems) if problems else
               "discovery, authentication, apply, refusals, settings and exact revert passed")
        if not problems:
            print("[SKIP] handoff-" + flavor + "/text-tab: stock script API cannot open TextFile tabs; "
                  "bridge text-tab refusal requires an interactive editor check", flush=True)
            print("[SKIP] handoff-" + flavor + "/capacity-exhaustion: multi-file 2 GiB and aggregate 4 GiB "
                  "staging exhaustion are source-audited; full-capacity stress not run", flush=True)
            print("[SKIP] handoff-" + flavor + "/scan-limits: unreadable-directory, exhausted scene-reference budget "
                  "and ambiguous filtered-tab branches are source-audited; fault setups not run", flush=True)
