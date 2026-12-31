#!/usr/bin/env python3
"""Gate orchestration tests; these never start an editor or launcher."""

import base64
import json
import re
import stat
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_gates as gates  # noqa: E402


class EditClient:
    """Small byte-backed oracle for the gate's expected tool sequence."""

    def __init__(self, workspace, fault=None):
        self.workspace = workspace
        self.fault = fault
        self.closed = False
        self.calls = []
        self.rows = []
        self.versions = {}
        self.initial = self.bytes()
        self.manifest = self.initial.copy()
        self.open = False
        self.unsaved = False
        self.pending = None
        self.previous = None
        self.redo = None
        self.actions = []
        self.pid = 100
        self.in_flight = None
        self.read_only_save = False
        (workspace.parent / "state/transactions").mkdir(parents=True)

    def bytes(self):
        return {p.relative_to(self.workspace).as_posix(): p.read_bytes()
                for p in self.workspace.rglob("*") if p.is_file()}

    def restore(self, contents):
        for p in self.workspace.rglob("*"):
            if p.is_file() and p.relative_to(self.workspace).as_posix() not in contents:
                p.unlink()
        for name, value in contents.items():
            p = self.workspace / name
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(value)

    def text(self):
        return re.search(r'^text = "(.*)"', (self.workspace / "main.tscn").read_text(), re.M)[1]

    def save(self, text):
        path = self.workspace / "main.tscn"
        path.write_text(re.sub(r'^text = ".*"', 'text = ' + json.dumps(text), path.read_text(), flags=re.M))
        self.unsaved = False

    def request(self, method, params=None, timeout=120):
        if self.fault == "timeout":
            raise RuntimeError("simulated failure")
        if method == "tools/list":
            names = ("host_info",) if self.fault == "missing" else gates.M2A_TOOLS
            tools = []
            for name in names:
                read = name in gates.M2A_READ_ONLY
                tools.append({"name": name, "inputSchema": {"properties": {"path": {}, "id": {"default": 0}, "to": {"default": -1}}},
                              "outputSchema": {"properties": {key: {} for key in
                                  gates.PIPELINE_KEYS | {"value", "path", "scene"}}},
                              "annotations": {"readOnlyHint": read, "openWorldHint": False,
                                  "idempotentHint": read or name in {"scene_open", "scene_save"},
                                  "destructiveHint": name in {"scene_close", "transaction_revert",
                                                             "rah_test_corrupt", "rah_test_write"}}})
            if self.fault == "defaults":
                next(t for t in tools if t["name"] == "transaction_revert")["inputSchema"] = {}
            if self.fault == "schema":
                tools[-2]["outputSchema"] = {}
            if self.fault == "annotation":
                tools[-2]["annotations"] = {}
            if self.fault != "sleep_schema" and "rah_test_write" in names:
                next(t for t in tools if t["name"] == "rah_test_write")["inputSchema"]["properties"]["sleep_ms"] = {
                    "type": "integer", "default": 0}
            return {"result": {"tools": tools}}
        name, args = params["name"], params["arguments"]
        self.calls.append((name, args))
        writes = set(gates.M2A_TOOLS) - gates.M2A_READ_ONLY
        if (name in writes or name == "transaction_list") and self.bytes() != self.manifest:
            if self.fault == "late_drift" and name == "transaction_list":
                pass
            elif self.fault != "drift":
                self.append("external", self.manifest, self.bytes(), [])
            elif name in writes:
                self.manifest = self.bytes()
        before = self.bytes()
        data = {}
        error = None
        reverts = []
        if name == "host_info":
            data = {"project": {"path": str(self.workspace)}, "pid": self.pid,
                    "session": "gate-edit", "ready": True}
        elif name == "scene_open":
            self.open = True
        elif name == "scene_list_open":
            data = {"scenes": [{"path": "res://main.tscn", "unsaved": self.unsaved}] if self.open else []}
        elif name == "scene_close":
            if self.unsaved and not args.get("discard"):
                error = "unsaved"
            else:
                self.open = self.unsaved = False
        elif name == "node_get_property":
            if not self.open and self.fault != "closed_read":
                error = "not_open"
            else:
                data = {"value": "wrong" if self.fault == "live" else
                        self.pending if self.unsaved else self.text()}
        elif name == "node_set_property" and args["node"] == "Player/Shape":
            error = "not_editable" if self.fault != "editable" else "bad_argument"
        elif name == "node_set_property" and args["property"] != "text":
            error = "bad_argument"
        elif name == "node_set_property":
            self.open = True
            self.previous = self.text()
            self.pending = args["value"]
            self.actions.append("Set text")
            data["value"] = self.pending
            if args.get("save", True):
                self.save(self.pending)
            else:
                self.unsaved = True
        elif name == "scene_save":
            if not (self.workspace / "main.tscn").stat().st_mode & stat.S_IWRITE:
                self.read_only_save = True
                if self.fault == "save_exception":
                    raise RuntimeError("save probe failed")
                error = "save_failed" if self.fault != "save_error" else "bad_argument"
                if self.fault == "save_accepted":
                    self.append(name, before, before, [])
            else:
                self.save(self.pending)
        elif name == "scene_read":
            data = {"nodes": [{"path": "Label", "properties": {"text": self.text()}}]}
        elif name == "editor_history":
            data = {"scene": {"actions": [] if self.fault == "history" else self.actions[:]}}
        elif name == "editor_undo":
            self.redo = self.text()
            self.save(self.previous)
        elif name == "editor_redo":
            self.save(self.redo)
        elif name == "check_invariants":
            data = {"valid": self.fault != "checker", "files": [
                {"valid": True, "errors": []} for path in args["paths"]]}
        elif name == "rah_test_write":
            path = self.workspace / args["path"].removeprefix("res://")
            if args.get("delete"):
                path.unlink()
            else:
                try:
                    contents = base64.b64decode(args["text"], validate=True) if args.get("base64") else args["text"].encode()
                except ValueError:
                    error = "bad_argument" if self.fault != "base64" else "save_failed"
                if not error:
                    path.write_bytes(contents)
                if not error and path.suffix == ".png" and self.fault != "sidecar":
                    Path(str(path) + ".import").write_bytes(b"import")
        elif name == "rah_test_corrupt":
            error = "invariant_failed"
            if not self.unsaved and self.fault != "reload":
                self.actions = []
            if self.fault == "corrupt":
                (self.workspace / "other.txt").write_bytes(b"damage")
        elif name == "transaction_list":
            rows = self.rows if self.fault == "order" else self.rows[::-1]
            data = {"transactions": rows[:]}
        elif name == "transaction_revert":
            has_id, has_to = args.get("id", 0) > 0, args.get("to", -1) >= 0
            if has_id == has_to:
                error = "bad_argument" if self.fault != "argument" else "conflict"
            elif has_to:
                reverts = [row["id"] for row in self.rows if row["id"] > args["to"]][::-1]
                self.restore(self.initial)
                if self.fault == "rollback":
                    (self.workspace / "other.txt").write_bytes(b"damage")
            else:
                tid = args["id"]
                touched = set(self.rows[tid - 1]["changed"])
                later = [row for row in self.rows if row["id"] > tid and
                         (touched & set(row["changed"]) or
                          ("gate.tres" in touched and "dependent.tscn" in row["changed"]))]
                if later and not args.get("cascade"):
                    error = "conflict" if self.fault != "conflict" else "bad_argument"
                else:
                    selected = [row["id"] for row in later][::-1] + [tid]
                    reverts = selected
                    desired = self.bytes()
                    for selected_id in selected:
                        old, new = self.versions[selected_id]
                        for path in old.keys() | new.keys():
                            if old.get(path) != new.get(path):
                                if path in old:
                                    desired[path] = old[path]
                                else:
                                    desired.pop(path, None)
                    if self.fault == "stamp" and desired.get("gate.txt") == b"BBBB":
                        desired["gate.txt"] = b"AAAA"
                    if self.fault == "interrupted_revert" and "interrupted.txt" in before:
                        desired["interrupted.txt"] = before["interrupted.txt"]
                    self.restore(desired)
            if not error:
                self.unsaved = False
        if error:
            details = {"code": error, "stale_scripts": []}
            if self.fault == "stale_scripts":
                details.pop("stale_scripts")
            if name == "rah_test_corrupt" and self.unsaved and self.fault != "stale":
                details["stale_scenes"] = ["res://main.tscn"]
            return {"result": {"isError": True, "content": [
                {"type": "text", "text": "refused\ndetails: " + json.dumps(details)}]}}
        if name in writes:
            after = self.bytes()
            dependents = ["res://dependent.tscn"] if (name == "rah_test_write" and
                args.get("path") == "res://gate.tres" and "dependent.tscn" in after) else []
            data.update(transaction=None, new_warnings=[], invariants={"valid": True, "files": []},
                        dependents_checked=dependents if self.fault != "dependent_empty" else [], stale_scripts=[])
            if before != after:
                row = self.append(name, before, after, reverts)
                data["transaction"] = {"id": row["id"], "changed": row["changed"]}
            if self.fault == "envelope":
                data.pop("new_warnings")
            if self.fault == "dependents":
                data.pop("dependents_checked")
            if self.fault == "stale_scripts":
                data.pop("stale_scripts")
        return {"result": {"structuredContent": data}}

    def append(self, name, before, after, reverts):
        changed = sorted(p for p in before.keys() | after.keys() if before.get(p) != after.get(p))
        tid = len(self.rows) + 1
        row = {"id": tid, "tool": name, "time": tid, "changed": changed,
               "reverts": None if self.fault == "reverts" else [] if self.fault == "reverts_missing" else reverts}
        self.rows.append(row)
        self.versions[tid] = (before.copy(), after.copy())
        self.manifest = after.copy()
        log = self.workspace.parent / "state/transactions/log.jsonl"
        log.write_text("".join(json.dumps(item) + "\n" for item in self.rows))
        if self.fault == "log_file_path":
            with log.open("a") as stream:
                stream.write(json.dumps({"arguments": {"path": chr(65) + ":/<folder>/file"}}) + "\n")
        return row

    def send(self, method, params):
        self.calls.append((params["name"], params["arguments"]))
        self.in_flight = (99, self.bytes())
        (self.workspace / "interrupted.txt").write_bytes(b"interrupted")
        (self.workspace.parent / "state/transactions/pending.json").write_text(
            json.dumps({"tool": "rah_test_write", "before": {}}))
        return 99

    def wait_for(self, pred, timeout):
        if timeout <= 15:
            return {"id": 99, "result": {}} if self.fault == "sleep_early" else None
        self.pid += 1
        log = self.workspace.parent / "state/transactions/log.jsonl"
        if self.fault == "truncated":
            self.fault = "timeout"
        else:
            log.write_bytes(log.read_bytes().removesuffix(b'{"id":'))
        if self.fault == "restart":
            self.rows.clear()
        if self.fault == "notification_path":
            return {"method": "notifications/message", "text": chr(65) + ":/<folder>/file"}
        note = {"method": "notifications/message"}
        if self.in_flight:
            rid, before = self.in_flight
            if self.fault != "interrupted_missing":
                row = self.append("interrupted", before, self.bytes(), [])
                row["changed"] = ["res://interrupted.txt"]
                row["interrupted_tool"] = "wrong" if self.fault == "interrupted_tool" else "rah_test_write"
                if self.fault == "interrupted_changed":
                    row["changed"] = []
            else:
                self.manifest = self.bytes()
            (self.workspace.parent / "state/transactions/pending.json").unlink()
            reply = {"id": rid, "error": {"code": -32603}}
            if self.fault == "interrupted_reply":
                reply = {"id": rid, "result": {}}
            self.in_flight = None
            for message in ([note, reply] if self.fault == "notification_first" else [reply, note]):
                if pred(message):
                    return message
            return None
        return note if pred(note) else None

    def close(self):
        self.closed = True
        return 0


class EditGateTests(unittest.TestCase):
    def run_gate(self, fault=None):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            folder = "session/workspace" if fault == "no_layout" else "session/project"
            workspace = gates.fresh_fixture(root, folder, "read_surface")
            client = EditClient(workspace, fault)
            records = []
            with patch("rah_tier0_gate.run", return_value=[]), patch.object(gates, "start_client", return_value=client) as start, \
                    patch.object(gates, "initialize"), \
                    patch.object(gates.subprocess, "run", return_value=SimpleNamespace(returncode=0)) as kill, \
                    patch.object(gates, "record", side_effect=lambda *r: records.append(r)):
                gates.gate_edit(None, root)
            self.assertTrue(client.closed)
            self.assertEqual(start.call_args.kwargs["env_overlay"],
                             {"RAH_TEST_TOOLS": "1"})
            self.assertIs(start.call_args.kwargs["test_tools"], True)
            self.assertNotIn(str(root), records[0][2])
            self.assertTrue((workspace / "main.tscn").stat().st_mode & stat.S_IWRITE)
            return records[0], client, kill

    def test_complete_flow_including_restart(self):
        record, client, kill = self.run_gate()
        self.assertTrue(record[1], record[2])
        self.assertEqual(kill.call_count, 2)
        self.assertEqual([c.args[0] for c in kill.call_args_list],
                         [["taskkill", "/PID", str(pid), "/F"] for pid in (100, 101)])
        self.assertTrue(client.read_only_save)
        self.assertIn(("rah_test_write", {"path": "res://interrupted.txt", "text": "interrupted",
                                         "sleep_ms": 60000}), client.calls)
        direct = next(i for i, (name, args) in enumerate(client.calls)
                      if name == "rah_test_write" and args.get("text") == "AAAA")
        self.assertEqual([name for name, args in client.calls[direct + 1:direct + 4]],
                         ["transaction_list"] * 3)
        self.assertIn(("transaction_revert", {"id": 0, "to": 0}), client.calls)
        last_revert = max(i for i, (name, args) in enumerate(client.calls) if name == "transaction_revert")
        self.assertTrue(any(name == "node_get_property" for name, args in client.calls[last_revert + 1:]))

    def test_detects_contract_regressions(self):
        for fault, message in (("history", "editor_history lacks"), ("envelope", "lacks new_warnings"),
                               ("order", "not newest first"), ("rollback", "differs from fixture"),
                               ("corrupt", "failed call changed workspace"), ("reverts", "reverts is not an id list"),
                               ("argument", "did not return bad_argument"),
                               ("conflict", "did not return conflict"), ("restart", "restart lost"),
                               ("notification_path", "contains an absolute path"),
                               ("log_file_path", "transaction log contains an absolute path"),
                               ("checker", "invariant report is not valid"),
                               ("live", "live label text differs"), ("stale", "rollback lacks stale scene"),
                               ("schema", "output schema lacks pipeline keys"),
                               ("annotation", "annotation"), ("sidecar", "image transaction lacks import sidecar"),
                               ("truncated", "inconclusive"), ("drift", "direct write lacks external transaction"),
                               ("stamp", "same-stamp bytes were not stored"),
                               ("defaults", "transaction_revert defaults differ"),
                               ("reverts_missing", "revert transaction ids differ"),
                               ("reload", "clean rollback did not reload scene history")):
            with self.subTest(fault=fault):
                record, _, _ = self.run_gate(fault)
                self.assertFalse(record[1])
                self.assertIn(message, record[2])

    def test_round_three_regressions(self):
        for fault, message in (("closed_read", "did not return not_open"),
                               ("editable", "did not return not_editable"),
                               ("save_error", "did not return save_failed"),
                               ("save_accepted", "scene_save failed call changed transaction history"),
                               ("base64", "did not return bad_argument"),
                               ("dependents", "lacks dependents_checked path list"),
                               ("dependent_empty", "write lacks checked dependent scene"),
                               ("stale_scripts", "lacks empty stale_scripts"),
                               ("sleep_schema", "rah_test_write lacks sleep_ms"),
                               ("sleep_early", "delayed write was not pending"),
                               ("interrupted_missing", "interrupted transaction missing"),
                               ("interrupted_tool", "interrupted tool differs"),
                               ("interrupted_changed", "interrupted changed files differ"),
                               ("interrupted_reply", "interrupted call lacks launcher error"),
                               ("interrupted_revert", "interrupted revert bytes differ")):
            with self.subTest(fault=fault):
                record, _, _ = self.run_gate(fault)
                self.assertFalse(record[1])
                self.assertIn(message, record[2])

    def test_read_only_attribute_cleared_on_save_exception(self):
        record, client, _ = self.run_gate("save_exception")
        self.assertTrue(client.read_only_save)
        self.assertIn("inconclusive", record[2])

    def test_pending_restart_accepts_notification_before_call_error(self):
        record, _, _ = self.run_gate("notification_first")
        self.assertTrue(record[1], record[2])

    def test_late_drift_failure_does_not_break_existing_revert_probe(self):
        record, _, _ = self.run_gate("late_drift")
        self.assertEqual(record, ("edit", False, "direct write lacks external transaction"))

    def test_pending_probe_requires_marker_and_flushed_bytes(self):
        cases = ((None, b"interrupted", False), ('{', b"interrupted", False),
                 ('{"tool":"other"}', b"interrupted", False),
                 ('{"tool":"rah_test_write"}', None, False),
                 ('{"tool":"rah_test_write"}', b"partial", False),
                 ('{"tool":"rah_test_write"}', b"interrupted", True))
        for marker, contents, expected in cases:
            with self.subTest(marker=marker, contents=contents), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                workspace = root / "project"
                workspace.mkdir()
                state = root / "state/transactions"
                state.mkdir(parents=True)
                if marker is not None:
                    (state / "pending.json").write_text(marker)
                if contents is not None:
                    (workspace / "interrupted.txt").write_bytes(contents)
                client = SimpleNamespace(wait_for=lambda pred, timeout: None)
                with patch.object(gates.time, "monotonic", side_effect=[0, 0, 0, 2]):
                    self.assertEqual(gates.edit_wait_pending(client, 99, workspace, timeout=1), expected)

    def test_pending_probe_rejects_an_already_completed_call(self):
        client = SimpleNamespace(wait_for=lambda pred, timeout: {"id": 99, "result": {}})
        with tempfile.TemporaryDirectory() as tmp:
            self.assertFalse(gates.edit_wait_pending(client, 99, Path(tmp)))

    def test_crash_probe_requires_documented_session_layout(self):
        record, _, _ = self.run_gate("no_layout")
        self.assertFalse(record[1])
        self.assertIn("inconclusive", record[2])

    def test_missing_tools_and_exceptions_close_without_crashing(self):
        for fault in ("missing", "timeout"):
            with self.subTest(fault=fault):
                record, _, kill = self.run_gate(fault)
                self.assertFalse(record[1])
                self.assertIn("missing tool node_set_property" if fault == "missing" else "inconclusive", record[2])
                kill.assert_not_called()

    def test_old_launcher_flag_refusal_is_a_decision_failure(self):
        client = SimpleNamespace(proc=SimpleNamespace(poll=lambda: 1),
                                 stderr=["unknown option"], close=lambda: 1)
        records = []
        with tempfile.TemporaryDirectory() as tmp, patch("rah_tier0_gate.run", return_value=[]), patch.object(gates, "start_client", return_value=client), \
                patch.object(gates, "initialize", side_effect=RuntimeError("no reply")), \
                patch.object(gates, "record", side_effect=lambda *r: records.append(r)):
            gates.gate_edit(None, Path(tmp))
        self.assertEqual(records, [("edit", False, "launcher lacks --test-tools support")])

    def test_write_shape_uses_full_diff_and_null_for_no_changes(self):
        before, after = {"main.tscn": "a", "removed": "b"}, {"main.tscn": "c", "added": "d"}
        valid = {"transaction": {"id": 1, "changed": ["res://main.tscn", "removed", "added"]},
                 "new_warnings": [], "dependents_checked": []}
        self.assertEqual(gates.edit_transaction_problems(valid, before, after), [])
        self.assertEqual(gates.edit_transaction_problems({"transaction": None, "new_warnings": [],
                                                        "dependents_checked": []}, before, before), [])
        for invalid in ({}, {"transaction": {"id": True, "changed": ["main.tscn"]}},
                        {"transaction": {"id": 1, "changed": ["main.tscn", "removed", "added", "added"]}}):
            self.assertTrue(gates.edit_transaction_problems(invalid, before, after))
        self.assertTrue(gates.edit_transaction_problems(valid, before, before))
        for dependents in (None, 1, "res://dependent.tscn", {}, [1]):
            with self.subTest(dependents=dependents):
                self.assertIn("write lacks dependents_checked path list", gates.edit_transaction_problems(
                    {**valid, "dependents_checked": dependents}, before, after))

    def test_invariant_report_requires_valid_files_and_empty_errors(self):
        valid = {"valid": True, "files": [{"valid": True, "errors": []}]}
        self.assertEqual(gates.edit_invariant_problems(valid), [])
        for data in ({}, {"valid": False, "files": []}, {"valid": True, "files": None},
                     {"valid": True, "files": [{"valid": False, "errors": []}]},
                     {"valid": True, "files": [{"valid": True, "errors": ["failure"]}]}):
            self.assertTrue(gates.edit_invariant_problems(data))

    def test_environment_overlay_does_not_mutate_parent_or_defaults(self):
        cfg = SimpleNamespace(work=Path("<work>"))
        with patch.dict(gates.os.environ, {"RAH_TEST_TOOLS": "parent"}), \
                patch.object(gates, "MCPClient") as client:
            gates.start_client(cfg, Path("project"), Path("data"), "test", {"RAH_TEST_TOOLS": "1"})
            self.assertEqual(client.call_args.args[1]["RAH_TEST_TOOLS"], "1")
            self.assertNotIn("--test-tools", client.call_args.args[0])
            gates.start_client(cfg, Path("project"), Path("data"), "test", test_tools=True)
            self.assertIn("--test-tools", client.call_args.args[0])
            gates.start_client(cfg, Path("project"), Path("data"), "test")
            self.assertEqual(client.call_args.args[1]["RAH_TEST_TOOLS"], "parent")
            self.assertEqual(gates.os.environ["RAH_TEST_TOOLS"], "parent")


if __name__ == "__main__":
    unittest.main(verbosity=2)
