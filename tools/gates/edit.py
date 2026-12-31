"""Edit (M2a) gate: scene writes, invariants, editor undo and persistent transactions."""

from __future__ import annotations

from pathlib import Path
import base64
import json
import os
import re
import stat
import subprocess
import time

import rah_build  # noqa: E402

from .common import MCPClient, canonical, fresh_fixture, initialize, record, start_client
from .protocol import protocol_error_code, protocol_error_details, protocol_has_path, protocol_snapshot

M2A_TOOLS = ("host_info", "scene_read", "scene_open", "scene_list_open", "scene_save",
             "scene_close", "node_set_property", "editor_history", "editor_undo",
             "editor_redo", "check_invariants", "transaction_list", "transaction_revert",
             "rah_test_corrupt", "rah_test_write", "node_get_property")


def edit_transaction_problems(data: dict, before: dict, after: dict) -> list[str]:
    """Compare the write envelope with actual changes, including added/deleted files."""
    problems = []
    changed = {path for path in before.keys() | after.keys() if before.get(path) != after.get(path)}
    if "new_warnings" not in data:
        problems.append("write lacks new_warnings")
    dependents = data.get("dependents_checked")
    if not isinstance(dependents, list) or not all(isinstance(path, str) for path in dependents):
        problems.append("write lacks dependents_checked path list")
    if not changed:
        if "transaction" not in data or data["transaction"] is not None:
            problems.append("unchanged write transaction is not null")
        return problems
    transaction = data.get("transaction")
    if not isinstance(transaction, dict):
        return problems + ["changed write lacks transaction"]
    if type(transaction.get("id")) is not int or transaction["id"] <= 0:
        problems.append("transaction id is not a positive integer")
    paths = transaction.get("changed")
    if not isinstance(paths, list) or not all(isinstance(path, str) for path in paths):
        problems.append("transaction changed paths missing")
    else:
        paths = [path.removeprefix("res://") for path in paths]
        if len(paths) != len(set(paths)) or set(paths) != changed:
            problems.append("transaction changed paths differ from workspace diff")
    return problems


def edit_action_names(value) -> list[str]:
    """History nesting and localized action names are not fixed by M2a."""
    names = []
    if isinstance(value, dict):
        for key, item in value.items():
            if key == "actions" and isinstance(item, list):
                names.extend(action if isinstance(action, str) else action.get("name", "")
                             for action in item if isinstance(action, (str, dict)))
            else:
                names.extend(edit_action_names(item))
    elif isinstance(value, list):
        for item in value:
            names.extend(edit_action_names(item))
    return [name for name in names if isinstance(name, str) and name]

M2A_READ_ONLY = {"host_info", "scene_read", "scene_list_open", "editor_history",
                 "check_invariants", "transaction_list", "node_get_property"}

PIPELINE_KEYS = {"transaction", "new_warnings", "invariants", "dependents_checked",
                 "dependents_capped", "stale_scenes", "stale_scripts", "restart_recommended", "save_warnings"}


def edit_descriptor_problems(tools: dict) -> list[str]:
    problems = []
    for name in M2A_TOOLS:
        if name not in tools:
            problems.append("missing tool " + name)
            continue
        descriptor = tools[name]
        if name in {"host_info", "scene_read"}:
            continue
        read_only = name in M2A_READ_ONLY
        annotations = descriptor.get("annotations", {})
        for key, expected in (("readOnlyHint", read_only), ("openWorldHint", False),
                              ("destructiveHint", name in {"scene_close", "transaction_revert",
                                                           "rah_test_corrupt", "rah_test_write"}),
                              ("idempotentHint", read_only or name in {"scene_open", "scene_save"})):
            if annotations.get(key) is not expected:
                problems.append(name + " annotation " + key + " differs")
        if not read_only:
            props = descriptor.get("outputSchema", {}).get("properties", {})
            if not PIPELINE_KEYS <= props.keys():
                problems.append(name + " output schema lacks pipeline keys")
    if "transaction_revert" in tools:
        props = tools["transaction_revert"].get("inputSchema", {}).get("properties", {})
        if props.get("id", {}).get("default") != 0 or props.get("to", {}).get("default") != -1:
            problems.append("transaction_revert defaults differ")
    return problems


def edit_invariant_problems(data: dict) -> list[str]:
    files = data.get("files")
    if (data.get("valid") is not True or not isinstance(files, list)
            or not all(isinstance(item, dict) and item.get("valid") is True
                       and item.get("errors") == [] for item in files)):
        return ["invariant report is not valid"]
    return []


def edit_wait_pending(c: MCPClient, rid: int, workspace: Path, timeout: float = 15) -> bool:
    """Observe the durable pending marker and flushed bytes before killing the sandbox."""
    pending = workspace.parent / "state/transactions/pending.json"
    target = workspace / "interrupted.txt"
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if c.wait_for(lambda m: m.get("id") == rid, min(0.1, max(0, deadline - time.monotonic()))) is not None:
            return False  # An early response is not an interrupted write.
        try:
            marker = json.loads(pending.read_text(encoding="utf-8"))
            if marker.get("tool") == "rah_test_write" and target.read_bytes() == b"interrupted":
                return True
        except (OSError, ValueError):
            pass  # The main thread may still be flushing either file.
    return False


def gate_edit(cfg: rah_build.Config, tmp: Path) -> None:
    """M2a write contract, exercised only in a disposable launcher workspace."""
    problems = []
    c = None
    unsupported_flag = False
    project = fresh_fixture(tmp, "edit-project", "read_surface")
    fixture = protocol_snapshot(project)

    def check(ok, message):
        if not ok:
            problems.append(message)

    try:
        c = start_client(cfg, project, tmp / "edit-data", "gate-edit",
                         env_overlay={"RAH_TEST_TOOLS": "1"}, test_tools=True)
        try:
            initialize(c)
        except Exception:
            if (c.proc.poll() is not None
                    and any("unknown option" in line for line in c.stderr)):
                unsupported_flag = True
                problems.append("launcher lacks --test-tools support")
                return
            raise
        listing = c.request("tools/list", timeout=900)
        check(not protocol_has_path(listing), "tools/list contains an absolute path")
        tools = {t["name"]: t for t in listing.get("result", {}).get("tools", [])}
        problems.extend(edit_descriptor_problems(tools))
        if any(name not in tools for name in M2A_TOOLS if name not in {"node_get_property", "rah_test_write"}):
            return

        def call(name, arguments=None, error=None, timeout=120):
            reply = c.request("tools/call", {"name": name, "arguments": arguments or {}}, timeout=timeout)
            check(not protocol_has_path(reply, name == "host_info"), name + " contains an absolute path")
            result = reply.get("result", {})
            if error is not None:
                check("error" not in reply and result.get("isError") is True
                      and protocol_error_code(result) == error, name + " did not return " + error)
                return {"details": protocol_error_details(result)}
            if "error" in reply or result.get("isError") is True:
                problems.append(name + " call failed")
                raise RuntimeError("edit call failed")
            data = result.get("structuredContent")
            if not isinstance(data, dict):
                problems.append(name + " lacks structuredContent")
                raise RuntimeError("edit result unavailable")
            return data

        info = call("host_info", timeout=900)
        workspace_value = info.get("project", {}).get("path")
        if (info.get("ready") is not True or not isinstance(workspace_value, str)
                or not Path(workspace_value).is_dir() or canonical(workspace_value) == canonical(project)):
            problems.append("edit workspace copy unavailable")
            return
        workspace = Path(workspace_value)
        # The session's starting state is the workspace once the editor is ready: the fixture's
        # files unchanged, plus the importer's sidecars from the first scan. Reverts go back to it.
        initial = protocol_snapshot(workspace)
        check(all(initial.get(path) == digest for path, digest in fixture.items()),
              "initial workspace changed fixture files")
        check(all(path.endswith((".uid", ".import")) for path in initial.keys() - fixture.keys()),
              "initial workspace has unexpected new files")
        baseline = initial

        def write(name, arguments):
            before = protocol_snapshot(workspace)
            earlier = transactions()
            data = call(name, arguments)
            after = protocol_snapshot(workspace)
            problems.extend(name + ": " + p for p in
                            edit_transaction_problems(data, before, after))
            rows = transactions()
            if before == after:
                check(rows == earlier, name + " unchanged call changed transaction history")
            else:
                transaction = data.get("transaction")
                check(bool(rows) and (rows[1:] == earlier or
                      (len(rows) > 1 and rows[1].get("tool") == "external" and rows[2:] == earlier)),
                      name + " transaction history append differs")
                if rows and isinstance(transaction, dict):
                    check(rows[0].get("id") == transaction.get("id") and rows[0].get("tool") == name,
                          name + " transaction_list entry differs")
            if name == "transaction_revert":
                check(data.get("stale_scripts") == [], "revert lacks empty stale_scripts")
                transaction = data.get("transaction")
                if isinstance(transaction, dict):
                    row = next((r for r in rows if r["id"] == transaction["id"]), {})
                    expected = None
                    if arguments.get("to", -1) >= 0:
                        expected = [r["id"] for r in earlier if r["id"] > arguments["to"]]
                    elif not arguments.get("cascade"):
                        expected = [arguments["id"]]
                    if expected is not None:
                        check(row.get("reverts") == expected, "revert transaction ids differ")
                if arguments.get("to") == 0:
                    check(after == baseline, "rollback to zero differs from initial state")
                scenes = call("scene_list_open").get("scenes", [])
                if any(item.get("path") == scene for item in scenes):
                    match = re.search(r'^text = (".*")$', (workspace / "main.tscn").read_text(), re.M)
                    check(match is not None, "reverted scene text unavailable")
                    if match:
                        live_text_is(json.loads(match[1]))
            props = tools[name].get("outputSchema", {}).get("properties", {})
            schema = tools[name].get("outputSchema", {})
            check(schema.get("additionalProperties") is not False or all(key in props for key in data),
                  name + " result keys absent from output schema")
            return data

        def failed_write(name, arguments, error):
            before = protocol_snapshot(workspace)
            earlier = transactions()
            data = call(name, arguments, error=error)
            check(protocol_snapshot(workspace) == before, name + " failed call changed workspace")
            check(transactions() == earlier, name + " failed call changed transaction history")
            return data

        def transactions():
            rows = call("transaction_list", {"limit": 1000}).get("transactions")
            if not isinstance(rows, list) or not all(isinstance(row, dict) for row in rows):
                raise RuntimeError("transaction list unavailable")
            check(all(isinstance(row.get("reverts"), list)
                      and all(type(tid) is int and tid > 0 for tid in row["reverts"]) for row in rows),
                  "transaction_list reverts is not an id list")
            ids = [row.get("id") for row in rows]
            check(all(type(tid) is int and tid > 0 for tid in ids), "transaction_list id differs")
            if all(type(tid) is int for tid in ids):
                check(ids == sorted(set(ids), reverse=True), "transaction_list is not newest first")
            return rows

        def transaction_id(data):
            transaction = data.get("transaction")
            if not isinstance(transaction, dict) or type(transaction.get("id")) is not int:
                raise RuntimeError("transaction id unavailable")
            tid = transaction["id"]
            check(any(row.get("id") == tid for row in transactions()), "write missing from transaction_list")
            return tid

        scene = "res://main.tscn"

        def set_text(text, save=True):
            data = write("node_set_property", {"scene": scene, "node": "Label", "property": "text",
                                                "value": text, "save": save})
            check(data.get("value") == text, "node_set_property stored value differs")
            return data

        def live_text_is(text):
            if "node_get_property" in tools:
                data = call("node_get_property", {"scene": scene, "node": "Label", "property": "text"})
                check(data.get("value") == text, "live label text differs")

        def invariants():
            data = call("check_invariants", {"paths": [scene]})
            problems.extend(edit_invariant_problems(data))
            check(len(data.get("files", [])) == 1, "invariant report lacks scene")

        def text_is(text):
            live_text_is(text)
            data = call("scene_read", {"path": scene, "node": "Label"})
            check(any(n.get("path") == "Label" and n.get("properties", {}).get("text") == text
                      for n in data.get("nodes", [])), "scene_read label text differs")
            check(('text = ' + json.dumps(text)).encode() in (workspace / "main.tscn").read_bytes(),
                  "saved label text differs")

        write("scene_open", {"path": scene})
        history = edit_action_names(call("editor_history", {"scene": scene}))
        first = transaction_id(set_text("RAH edit gate first"))
        text_is("RAH edit gate first")
        invariants()
        actions = edit_action_names(call("editor_history", {"scene": scene}))
        check(bool(actions) and actions != history, "editor_history lacks new named action")
        transaction_id(write("editor_undo", {"scene": scene}))
        text_is("RAH fixture")
        transaction_id(write("editor_redo", {"scene": scene}))
        text_is("RAH edit gate first")
        check(any(row.get("id") == first for row in transactions()), "earlier transaction missing")
        write("transaction_revert", {"id": 0, "to": 0})
        text_is("RAH fixture")
        check(protocol_snapshot(workspace) == baseline, "rollback to zero differs from fixture")

        set_text("RAH edit gate unsaved", save=False)
        scenes = call("scene_list_open").get("scenes", [])
        check(any(s.get("path") == scene and s.get("unsaved") is True for s in scenes),
              "scene_list_open lacks unsaved scene")
        failed_write("scene_close", {"path": scene}, "unsaved")
        write("scene_close", {"path": scene, "discard": True})
        check(not any(s.get("path") == scene for s in call("scene_list_open").get("scenes", [])),
              "discard did not close scene")
        check(protocol_snapshot(workspace) == baseline, "discard changed workspace")
        if "node_get_property" in tools:
            failed_write("node_get_property", {"scene": scene, "node": "Label", "property": "text"}, "not_open")
            check(not any(s.get("path") == scene for s in call("scene_list_open").get("scenes", [])),
                  "closed-scene read opened scene")

        write("scene_open", {"path": scene})
        corrupt_args = {"path": scene}
        set_text("RAH edit gate clean rollback")
        check(bool(edit_action_names(call("editor_history", {"scene": scene}))),
              "clean rollback probe lacks editor history")
        failed_write("rah_test_corrupt", corrupt_args, "invariant_failed")
        live_text_is("RAH edit gate clean rollback")
        check(not edit_action_names(call("editor_history", {"scene": scene})),
              "clean rollback did not reload scene history")
        check(any(s.get("path") == scene for s in call("scene_list_open").get("scenes", [])),
              "clean rollback closed scene")
        write("transaction_revert", {"to": 0})
        set_text("RAH edit gate stale", save=False)
        stale = failed_write("rah_test_corrupt", corrupt_args, "invariant_failed")
        check(scene in stale.get("details", {}).get("stale_scenes", []), "rollback lacks stale scene")
        check(stale.get("details", {}).get("stale_scripts") == [], "rollback lacks empty stale_scripts")
        live_text_is("RAH edit gate stale")
        check(any(s.get("path") == scene and s.get("unsaved") is True
                  for s in call("scene_list_open").get("scenes", [])), "rollback lost unsaved scene")
        write("scene_close", {"path": scene, "discard": True})
        write("scene_open", {"path": scene})
        invariants()
        failed_write("transaction_revert", {}, "bad_argument")
        failed_write("transaction_revert", {"id": 0, "to": -1}, "bad_argument")
        for prop, value in (("name", "Renamed"), ("script", None), ("owner", None),
                            ("visible_characters", 1.5), ("visible", 1)):
            failed_write("node_set_property", {"scene": scene, "node": "Label",
                                               "property": prop, "value": value}, "bad_argument")
        failed_write("transaction_revert", {"id": first, "to": 0}, "bad_argument")
        failed_write("node_set_property", {"scene": scene, "node": "Player/Shape",
                                           "property": "disabled", "value": True}, "not_editable")

        set_text("RAH edit gate read-only", save=False)
        scene_file = workspace / "main.tscn"
        mode = scene_file.stat().st_mode
        try:
            scene_file.chmod(mode & ~stat.S_IWRITE)
            check(not scene_file.stat().st_mode & stat.S_IWRITE, "read-only attribute unavailable")
            failed_write("scene_save", {"path": scene}, "save_failed")
        finally:
            scene_file.chmod(mode)
        write("scene_close", {"path": scene, "discard": True})
        write("transaction_revert", {"to": 0})

        # A deferred save also exercises the non-interactive scene_save path.
        write("scene_open", {"path": scene})
        set_text("RAH edit gate earlier", save=False)
        earlier = transaction_id(write("scene_save", {"path": scene}))
        transaction_id(set_text("RAH edit gate later"))
        later_bytes = protocol_snapshot(workspace)
        failed_write("transaction_revert", {"id": earlier}, "conflict")
        cascade_ids = [row["id"] for row in transactions() if row["id"] >= earlier]
        reverted = transaction_id(write("transaction_revert", {"id": earlier, "to": -1, "cascade": True}))
        live_text_is("RAH fixture")
        check(protocol_snapshot(workspace) == baseline, "cascade did not restore earlier bytes")
        check(next(row for row in transactions() if row["id"] == reverted).get("reverts") == cascade_ids,
              "revert transaction lacks reverts target")
        restored = transaction_id(write("transaction_revert", {"id": reverted}))
        check(protocol_snapshot(workspace) == later_bytes, "reverting revert did not restore edit")
        check(next(row for row in transactions() if row["id"] == restored).get("reverts") == [reverted],
              "second revert transaction lacks reverts target")
        text_is("RAH edit gate later")
        write("transaction_revert", {"to": 0})
        check(protocol_snapshot(workspace) == baseline, "second rollback differs from fixture")
        text_is("RAH fixture")

        if "rah_test_write" in tools:
            def test_write(path, text="", **options):
                return write("rah_test_write", {"path": "res://" + path, "text": text, **options})

            failed_write("rah_test_write", {"path": "res://invalid.txt", "text": "!!!!",
                                            "base64": True}, "bad_argument")
            transaction_id(test_write("gate.txt", "created"))
            check((workspace / "gate.txt").read_bytes() == b"created", "create bytes differ")
            transaction_id(test_write("gate.txt", "changed"))
            deleted = transaction_id(test_write("gate.txt", delete=True))
            check(not (workspace / "gate.txt").exists(), "delete kept file")
            write("transaction_revert", {"id": deleted})
            check((workspace / "gate.txt").read_bytes() == b"changed", "delete revert bytes differ")
            write("transaction_revert", {"to": 0})

            png = base64.b64encode((project / "art/dot.png").read_bytes()).decode("ascii")
            image = test_write("gate.png", png, base64=True)
            image_id = transaction_id(image)
            changed = image.get("transaction", {}).get("changed", [])
            check({"gate.png", "gate.png.import"} <= {p.removeprefix("res://") for p in changed},
                  "image transaction lacks import sidecar")
            check((workspace / "gate.png.import").is_file(), "image import sidecar unavailable")
            write("transaction_revert", {"id": image_id})
            check(not (workspace / "gate.png").exists() and not (workspace / "gate.png.import").exists(),
                  "image revert left file or sidecar")
            write("transaction_revert", {"to": 0})

            # Pin mtime to the preceding transaction's stamp: same second, same size, new bytes.
            test_write("gate.txt", "AAAA")
            old_rows = transactions()
            stamp = (workspace / "gate.txt").stat()
            (workspace / "gate.txt").write_bytes(b"BBBB")
            os.utime(workspace / "gate.txt", ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
            # No intervening write tool may trigger drift detection on behalf of this read.
            rows = transactions()
            external = [row for row in rows if row["id"] > old_rows[0]["id"] and row.get("tool") == "external"]
            check(len(external) == 1 and rows[1:] == old_rows, "direct write lacks external transaction")
            if not external:
                # Preserve the same-stamp revert probe after reporting missing read-side drift.
                test_write("trigger.txt", "trigger")
                rows = transactions()
                external = [row for row in rows if row["id"] > old_rows[0]["id"] and row.get("tool") == "external"]
            if len(external) == 1:
                check(set(external[0].get("changed", [])) in ({"gate.txt"}, {"res://gate.txt"}),
                      "external transaction changed files differ")
                write("transaction_revert", {"id": external[0]["id"]})
                check((workspace / "gate.txt").read_bytes() == b"AAAA", "external revert bytes differ")
                external_revert = transactions()[0]["id"]
                write("transaction_revert", {"id": external_revert})
                check((workspace / "gate.txt").read_bytes() == b"BBBB", "same-stamp bytes were not stored")
            write("transaction_revert", {"to": 0})

            resource = '[gd_resource type="Resource" format=3]\n\n[resource]\n'
            resource_id = transaction_id(test_write("gate.tres", resource))
            dependent = ('[gd_scene load_steps=2 format=3]\n\n'
                         '[ext_resource type="Resource" path="res://gate.tres" id="1"]\n\n'
                         '[node name="Dependent" type="Node"]\nmetadata/gate = ExtResource("1")\n')
            test_write("dependent.tscn", dependent)
            updated = test_write("gate.tres", resource + 'resource_name = "updated"\n')
            check("res://dependent.tscn" in updated.get("dependents_checked", []),
                  "write lacks checked dependent scene")
            failed_write("transaction_revert", {"id": resource_id}, "conflict")
            write("transaction_revert", {"to": 0})

        restart_id = transaction_id(set_text("RAH edit gate restart"))
        saved = protocol_snapshot(workspace)
        rows = transactions()
        pid = info.get("pid")
        if type(pid) is not int or pid <= 0:
            raise RuntimeError("sandbox pid unavailable")
        killed = subprocess.run(["taskkill", "/PID", str(pid), "/F"], capture_output=True, timeout=30)
        check(killed.returncode == 0, "sandbox kill failed")
        if killed.returncode != 0:
            raise RuntimeError("sandbox kill failed")
        if workspace.name != "project":
            raise RuntimeError("transaction store layout unavailable")
        log = workspace.parent / "state/transactions/log.jsonl"
        with log.open("ab") as stream:
            stream.write(b'{"id":')
        note = c.wait_for(lambda m: m.get("method") == "notifications/message", 300)
        check(note is not None, "no restart notification")
        if note is not None:
            check(not protocol_has_path(note), "restart notification contains an absolute path")
        replacement = call("host_info", timeout=900)
        check(replacement.get("ready") is True and type(replacement.get("pid")) is int
              and replacement["pid"] > 0 and replacement["pid"] != pid, "replacement sandbox unavailable")
        check(replacement.get("project", {}).get("path") == workspace_value, "restart changed workspace")
        check(replacement.get("session") == info.get("session"), "restart changed session")
        check(protocol_snapshot(workspace) == saved, "restart changed workspace bytes")
        check(transactions() == rows, "restart lost transaction history")
        write("scene_open", {"path": scene})
        transaction_id(write("transaction_revert", {"id": restart_id}))
        check(protocol_snapshot(workspace) == baseline, "post-restart revert differs from fixture")
        text_is("RAH fixture")

        sleep_schema = tools.get("rah_test_write", {}).get("inputSchema", {}).get("properties", {}).get("sleep_ms")
        check(isinstance(sleep_schema, dict), "rah_test_write lacks sleep_ms")
        if isinstance(sleep_schema, dict):
            saved = protocol_snapshot(workspace)
            rows = transactions()
            pid = replacement["pid"]
            rid = c.send("tools/call", {"name": "rah_test_write", "arguments": {
                "path": "res://interrupted.txt", "text": "interrupted", "sleep_ms": 60000}})
            pending = edit_wait_pending(c, rid, workspace)
            check(pending, "delayed write was not pending")
            if pending:
                killed = subprocess.run(["taskkill", "/PID", str(pid), "/F"], capture_output=True, timeout=30)
                check(killed.returncode == 0, "pending sandbox kill failed")
                if killed.returncode != 0:
                    raise RuntimeError("pending sandbox kill failed")
                # wait_for discards non-matches, so collect both messages in either order.
                messages = []

                def restarted(message):
                    if message.get("id") == rid or message.get("method") == "notifications/message":
                        messages.append(message)
                    return (any(m.get("id") == rid for m in messages)
                            and any(m.get("method") == "notifications/message" for m in messages))

                check(c.wait_for(restarted, 300) is not None, "pending restart messages missing")
                check(not protocol_has_path(messages), "pending restart contains an absolute path")
                check(any(m.get("id") == rid and m.get("error", {}).get("code") == -32603 for m in messages),
                      "interrupted call lacks launcher error")
                recovered = call("host_info", timeout=900)
                check(recovered.get("ready") is True and type(recovered.get("pid")) is int
                      and recovered["pid"] > 0 and recovered["pid"] != pid, "pending replacement unavailable")
                check(recovered.get("project", {}).get("path") == workspace_value
                      and recovered.get("session") == info.get("session"), "pending restart changed session")
                recovered_rows = transactions()
                interrupted = [r for r in recovered_rows if r["id"] > rows[0]["id"]
                               and r.get("tool") == "interrupted"]
                check(len(interrupted) == 1 and recovered_rows[1:] == rows, "interrupted transaction missing")
                if len(interrupted) == 1:
                    entry = interrupted[0]
                    check(entry.get("interrupted_tool") == "rah_test_write", "interrupted tool differs")
                    check(set(entry.get("changed", [])) == {"res://interrupted.txt"},
                          "interrupted changed files differ")
                    check((workspace / "interrupted.txt").read_bytes() == b"interrupted",
                          "interrupted write bytes differ")
                    write("transaction_revert", {"id": entry["id"]})
                    check(protocol_snapshot(workspace) == saved, "interrupted revert bytes differ")
            else:
                # Do not queue more calls behind a handler that failed the delay contract.
                return

        check(log.is_file(), "transaction log unavailable")
        if log.is_file():
            log_text = log.read_text(encoding="utf-8")
            check(not protocol_has_path(log_text), "transaction log contains an absolute path")
            try:
                entries = [json.loads(line) for line in log_text.splitlines() if line.strip()]
                check(len(entries) == len(transactions()), "recovered log entry count differs")
            except json.JSONDecodeError:
                problems.append("recovered log retains truncated line")
        check(protocol_snapshot(project) == fixture, "edit fixture copy changed")
    except Exception:  # noqa: BLE001
        problems.append("inconclusive: edit gate operation failed")
    finally:
        if c is not None:
            try:
                exit_code = c.close()
                if any("unknown option" in line for line in getattr(c, "stderr", [])):
                    unsupported_flag = True
                    problems[:] = [p for p in problems if p != "inconclusive: edit gate operation failed"]
                    problems.append("launcher lacks --test-tools support")
                if exit_code != 0 and not unsupported_flag:
                    problems.append("edit launcher shutdown failed")
            except Exception:
                problems.append("edit shutdown cleanup failed")
        from rah_tier0_gate import run as tier0_run
        problems.extend(tier0_run(cfg, tmp))
        detail = "; ".join(dict.fromkeys(problems)) if problems else "M2a and tier-0 edits, undo, invariants, exact reverts and restart match"
        record("edit", not problems, detail)
