"""Node gate orchestration and failure detection without starting an editor."""
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_gates as gates


class Client:
    def __init__(self, workspace, fault=None, refusal=False):
        self.workspace, self.fault, self.refusal = workspace, fault, refusal
        self.closed = False
        self.initial = (workspace / "plain.tscn").read_bytes()
        self.state = False
        self.serial = 0
        self.refused = False
        self.baseline_changed = False
        self.baseline_bytes = (workspace / "nodepaths.tscn").read_bytes()

    def request(self, method, params=None, **kwargs):
        if self.fault == "timeout":
            raise RuntimeError("private diagnostic")
        if method == "tools/list":
            names = gates.M2B_NODE_TOOLS + ("host_info", "scene_open", "scene_save", "scene_read",
                "node_get_property", "editor_history", "editor_undo", "editor_redo", "transaction_revert", "check_invariants")
            return {"result": {"tools": [dict(name=n, annotations={"readOnlyHint": False,
                "destructiveHint": n == "node_delete"}) for n in names
                if not (self.fault == "missing" and n == "node_add")]}}
        name, args = params["name"], params["arguments"]
        before = gates.protocol_snapshot(self.workspace)
        data = {}
        target = self.workspace / "plain.tscn"
        if name == "host_info":
            data = {"pid": 2 if self.refused and self.fault == "restart" else 1, "ready": True, "project": {"path": str(self.workspace)}}
        elif name == "scene_read":
            data = {"nodes": ([{"path": "Added", "name": "Added", "type": "Node", "properties": {}}]
                              if self.state else [])}
        elif name == "editor_history":
            data = {"actions": ["Create Node"] if self.state else [], "position": 0 if self.state else -1,
                    "unsaved": False, "global": {"actions": []}}
            if self.refused:
                for key, value in (("actions", ["Rejected"]), ("position", 7), ("unsaved", True)):
                    if self.fault == "refusal_" + key:
                        data[key] = value
            if self.fault == "history_missing":
                data.pop("position")
        elif name == "node_get_property":
            if args.get("node") == "BaselineRenamed" and self.baseline_changed:
                return {"result": {"structuredContent": {"value": "BaselineRenamed"}}}
            if not self.state:
                return {"result": {"isError": True, "structuredContent": {"details": {"code": "not_found"}}}}
            data = {"value": "Added"}
        elif name == "node_add":
            if "save" in args:
                raise AssertionError("default save was not exercised")
            if self.refusal:
                self.refused = True
                if self.fault == "refusal_write":
                    target.write_bytes(b"unexpected")
                code = "bad_argument" if self.fault == "wrong_error" else "not_found"
                return {"result": {"isError": True, "structuredContent": {"details": {"code": code}}}}
            data.update(scene=args["scene"], history="scene", node="Added", name="Added",
                        type="Node", script=None, created_properties=[])
            if self.fault == "result_node":
                data["node"] = "Wrong"
            self.state = True
            target.write_bytes(self.initial + b"\n; added\n")
        elif name == "node_instance":
            self.refused = True
            return {"result": {"isError": True, "structuredContent": {"details": {"code": "load_failed"}}}}
        elif name == "check_invariants":
            data = {"valid": False, "files": [{"path": "res://nodepaths.tscn", "valid": False,
                                               "errors": [{"check": "resave"}]}]}
        elif name == "node_rename":
            if self.fault == "baseline_write":
                return {"result": {"isError": True, "structuredContent": {"details": {"code": "invariant_failed"}}}}
            self.baseline_changed = True
            (self.workspace / "nodepaths.tscn").write_bytes(self.baseline_bytes + b"\n; renamed\n")
        elif name == "editor_undo":
            self.state = False
            if self.fault != "undo":
                target.write_bytes(self.initial)
        elif name == "editor_redo":
            self.state = True
            if self.fault != "redo":
                target.write_bytes(self.initial + b"\n; added\n")
        elif name == "transaction_revert":
            if self.baseline_changed:
                self.baseline_changed = False
                (self.workspace / "nodepaths.tscn").write_bytes(self.baseline_bytes)
                if self.fault != "warnings":
                    data["invariant_warnings"] = {"valid": False, "files": [
                        {"path": "res://nodepaths.tscn", "valid": False, "errors": [{"check": "resave"}]}]}
            self.state = False
            if self.fault != "revert":
                target.write_bytes(self.initial)
        if name not in {"host_info", "scene_read", "editor_history", "node_get_property", "check_invariants"}:
            after = gates.protocol_snapshot(self.workspace)
            changed = [p for p in before.keys() | after.keys() if before.get(p) != after.get(p)]
            self.serial += 1
            data.update(transaction={"id": self.serial, "changed": changed} if changed else None,
                        new_warnings=[], dependents_checked=[])
            if self.fault == "transaction" and name == "node_add":
                data["transaction"] = None
        return {"result": {"structuredContent": data}}

    def close(self):
        self.closed = True
        return 1 if self.fault == "close" else 0


class NodesGateTests(unittest.TestCase):
    def run_gate(self, fault=None, refusal=False, broken=False):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            workspace = gates.fresh_fixture(root, "workspace", "differential")
            gates.nodes_prepare_fixture(workspace)
            client = Client(workspace, fault, refusal)
            case = dict(scene="res://plain.tscn", operation="add", arguments={"type": "Node"},
                        expected="not_found" if refusal else "ok")
            if broken:
                case = dict(scene="res://plain.tscn", operation="instance", arguments={
                    "paths": ["res://gate_broken_child.tscn"]}, expected="load_failed", same_process=True)
            records = []
            with patch.object(gates, "start_client", return_value=client), \
                    patch.object(gates, "initialize"), patch.object(gates, "nodes_cases", return_value=[case]), \
                    patch.object(gates, "record", side_effect=lambda *r: records.append(r)):
                gates.gate_nodes(None, root)
            self.assertTrue(client.closed)
            self.assertEqual(len(records), 1)
            self.assertNotIn("private diagnostic", records[0][2])
            return records[0]

    def test_success_and_default_save(self):
        self.assertTrue(self.run_gate()[1])

    def test_detects_broken_restoration_and_transaction(self):
        for fault, message in (("undo", "undo changed no file"), ("redo", "redo changed no file"),
                               ("revert", "revert bytes differ"), ("transaction", "lacks transaction")):
            with self.subTest(fault=fault):
                record = self.run_gate(fault)
                self.assertFalse(record[1])
                self.assertIn(message, record[2])

    def test_missing_tools_timeouts_and_shutdown_fail_cleanly(self):
        for fault, message in (("missing", "missing tool node_add"), ("timeout", "inconclusive"),
                               ("close", "shutdown failed")):
            with self.subTest(fault=fault):
                record = self.run_gate(fault)
                self.assertFalse(record[1])
                self.assertIn(message, record[2])

    def test_refusals_require_error_and_unchanged_files(self):
        self.assertTrue(self.run_gate(refusal=True)[1])
        for fault, message in (("wrong_error", "refusal code differs"),
                               ("refusal_write", "refusal changed workspace"),
                               ("refusal_actions", "refusal changed editor history"),
                               ("refusal_position", "refusal changed editor history"),
                               ("refusal_unsaved", "refusal changed editor history"),
                               ("history_missing", "inconclusive")):
            record = self.run_gate(fault, refusal=True)
            self.assertFalse(record[1])
            self.assertIn(message, record[2])

    def test_broken_inheritance_keeps_process(self):
        self.assertTrue(self.run_gate(broken=True)[1])
        record = self.run_gate("restart", broken=True)
        self.assertFalse(record[1])
        self.assertIn("changed sandbox process", record[2])

    def test_baseline_write_and_restore_warnings_required(self):
        for fault, message in (("baseline_write", "node_rename call failed"),
                               ("warnings", "revert lacks baseline invariant warnings"),
                               ("result_node", "result created node differs")):
            record = self.run_gate(fault)
            self.assertFalse(record[1])
            self.assertIn(message, record[2])

    def test_fixture_seed_is_in_baseline(self):
        with tempfile.TemporaryDirectory() as folder:
            project = gates.fresh_fixture(Path(folder), "project", "differential")
            original = gates.protocol_snapshot(project)
            gates.nodes_prepare_fixture(project)
            seeded = gates.protocol_snapshot(project)
            self.assertEqual(seeded.keys() - original.keys(),
                             {"gate_broken_base.tscn", "gate_broken_child.tscn"})
            self.assertEqual(seeded["addons/rah_ct/plugin.gd"], original["addons/rah_ct/plugin.gd"])
            self.assertIn("EditorGateThingy", (project / "addons/rah_ct/plugin.gd").read_text())
            self.assertNotIn("[node", (project / "gate_broken_base.tscn").read_text())
            self.assertIn('path="res://gate_broken_base.tscn"',
                          (project / "gate_broken_child.tscn").read_text())

    def test_annotations_are_explicit(self):
        tools = {n: {"annotations": {"readOnlyHint": False, "destructiveHint": n == "node_delete"}}
                 for n in gates.M2B_NODE_TOOLS}
        self.assertEqual(gates.nodes_descriptor_problems(tools), [])
        for name in tools:
            broken = {**tools, name: {"annotations": {}}}
            self.assertTrue(gates.nodes_descriptor_problems(broken))
        self.assertEqual(len(gates.nodes_descriptor_problems({})), 5)

    def test_fixture_cases_cover_contract(self):
        cases = gates.nodes_cases()
        self.assertEqual({c["operation"] for c in cases}, {"add", "instance", "rename", "reparent", "delete"})
        self.assertTrue(any(c.get("unique_only") for c in cases))
        self.assertTrue({"root", "cyclic", "foreign", "inherited"} <= {c.get("expected_reason") for c in cases})
        for case in cases:
            self.assertTrue((gates.REPO / "tests/fixtures/differential" / case["scene"].removeprefix("res://")).is_file())

    def test_transform_tolerance_rejects_wrong_or_missing_values(self):
        a = {"type": "Transform2D", "text": "Transform2D(1, 0, 0, 1, 40, 60)"}
        b = {**a, "text": "Transform2D(1, 0, 0, 1, 40.00001, 60)"}
        self.assertTrue(gates.nodes_transform_equal(a, b))
        self.assertFalse(gates.nodes_transform_equal(a, {**a, "text": "Transform2D(1, 0, 0, 1, 41, 60)"}))
        self.assertFalse(gates.nodes_transform_equal({}, {}))
        self.assertFalse(gates.nodes_transform_equal(None, None))


if __name__ == "__main__":
    unittest.main(verbosity=2)
