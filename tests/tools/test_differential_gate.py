"""Fail-closed differential orchestration and comparison checks, without an editor."""

import copy
import json
import re
import shutil
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_gates as gates
import rah_diff
import rah_reference as reference


class ImportSnapshotTests(unittest.TestCase):
    def test_recheck_only_transient_import_backups_and_keep_all_differences(self):
        path = "res://art/hero.png.import~RF28923eba.TMP"
        backup = {path: b"old"}
        golden = {"labels": {"op": {"files": {}}}}
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            for first, second, expected, reads in (
                    (backup, backup, path, 2),
                    (backup, {"res://different": b""}, "res://different", 2),
                    ({"res://unrelated.TMP": b""}, {}, "res://unrelated.TMP", 1)):
                with self.subTest(expected=expected), patch.object(gates.os, "name", "nt"), \
                        patch.object(reference, "project_files", side_effect=[first, second]) as capture:
                    problems, _ = gates.differential_compare({}, {}, "op", golden, {}, root, root, root, [])
                    self.assertEqual(capture.call_count, reads)
                    self.assertIn(expected, problems[0])


# Cases whose RAH selection is empty on purpose (M6C-D8): script tools on several nodes clear it.
gates_multi_node_clears = {"plain-attach-script-to-two-nodes", "signals-detach-two-nodes"}


class Client:
    def __init__(self, project, work, case, fault):
        self.workspace = reference.fresh_project(reference.load_cases(), work / "workspace", case)
        # Copy settings too, as the real launcher does.
        for path, blob in reference.project_files(project).items():
            (self.workspace / path.removeprefix("res://")).write_bytes(blob)
        self.baseline = {p: p.read_bytes() for p in self.workspace.rglob("*") if p.is_file()}
        self.case, self.fault = case, fault
        self.calls, self.closed, self.stderr = [], False, []
        self.label, self.operated = None, False
        self.log = work / "data/workspaces/project/gate-differential/logs/editor.log"
        self.log.parent.mkdir(parents=True)
        self.log.write_text("")

    def request(self, method, params, timeout):
        name, args = params["name"], params["arguments"]
        self.calls.append((name, args))
        if self.fault == "timeout" and name in ("node_add", "node_delete", "node_rename", "node_reparent", "node_instance"):
            raise RuntimeError("private diagnostic")
        data = {}
        if name == "host_info":
            data = {"ready": True, "project": {"path": str(self.workspace)}}
        elif name == "editor_history":
            data = {"actions": [], "position": -1, "unsaved": False, "selection": [], "global": {"actions": [], "position": -1, "unsaved": False}}
            if not self.label and self.fault == "refusal_global" and any(n == "editor_history" for n, _ in self.calls[:-1]):
                data["global"] = {"actions": ["Leaked"], "position": 0, "unsaved": True}
            if self.label:
                golden = json.loads((gates.DIFFERENTIAL_ROOT / "golden" / self.case["id"] / "result.json").read_text())
                step = next(s for s in golden["driver"]["steps"] if s["op"] == "save" and s.get("label") == self.label)
                data = copy.deepcopy(step["history"])
                # RAH selects what the reference selects, except where a decision says it clears or leaves the selection unchanged.
                if self.case["id"] in gates_multi_node_clears:
                    data["selection"] = []
                elif self.case["operation"] in gates.SPRITE_FRAMES_WRITE_OPERATIONS:
                    if self.fault == "selection_target":
                        data["selection"] = [self.case["arguments"]["node"]]
                    elif self.fault == "selection_wrong":
                        data["selection"] = ["Unrelated"]
                    else:
                        data["selection"] = []
                else:
                    data["selection"] = list(reversed(step.get("selection", [])))
                if self.fault == "selection_extra": data["selection"].append("Unexpected")
                if self.fault == "selection_missing": data["selection"] = data["selection"][:-1]
                if self.case["id"] == "plain-add-explicit-name":
                    data["actions"] = ["Create Node"]
                    data["position"] = -1 if self.label == "undo" else 0
                if self.fault == "history_extra": data["actions"].append("Unexpected Action")
                if self.fault == "history_position": data["position"] += 1
            if self.fault == "refusal_history" and self.operated:
                data["position"] = 0
        elif name == "node_get_property":
            if self.fault == "refusal_reparent" and self.operated:
                return {"result": {"isError": True, "details": {"code": "not_found"}}}
            data = {"value": "changed" if self.fault == "refusal_live" and self.operated else args["node"].split("/")[-1]}
        elif name == "scene_list_open":
            data = {"scenes": [{"path": self.case["scene"], "unsaved": self.fault == "refusal_unsaved"}]}
        elif name.startswith("node_") and self.case["expected"] != "ok":
            self.operated = True
            if self.fault == "refusal_write":
                (self.workspace / "plain.tscn").write_bytes(b"changed")
            return {"result": {"isError": True, "details": {
                "code": "wrong" if self.fault == "refusal_code" else self.case["expected"],
                "reason": "wrong" if self.fault == "refusal_reason" else self.case.get("expected_reason")}}}
        elif name.startswith(("node_", "sprite_frames_")) or name in ("editor_undo", "editor_redo"):
            label = {"editor_undo": "undo", "editor_redo": "redo"}.get(name, "op")
            self.label, self.operated = label, True
            golden = json.loads((gates.DIFFERENTIAL_ROOT / "golden" / self.case["id"] / "result.json").read_text())
            for path in golden["labels"][label]["files"]:
                blob = (gates.DIFFERENTIAL_ROOT / "golden" / self.case["id"] / label / reference.golden_name(path)).read_bytes()
                if self.fault == label and path.endswith(".tscn"):
                    blob += b"\n; unexpected change\n"
                if path.endswith(".tscn"):
                    if self.fault == "uid": blob = blob.replace(b'uid="uid://', b'uid="uid://wrong', 1)
                    if self.fault == "seeded_id": blob = blob.replace(b'id="', b'id="wrong_', 1)
                    if self.fault == "crlf": blob = blob.replace(b"\n", b"\r\n")
                if self.fault == "changed_sidecar" and path.endswith(".uid"): blob += b"wrong"
                (self.workspace / path.removeprefix("res://")).write_bytes(blob)
            if self.fault == "dot_folder":
                (self.workspace / ".hidden").mkdir(exist_ok=True)
                (self.workspace / ".hidden/changed.txt").write_bytes(b"extra")
            if self.fault == "extra_file":
                (self.workspace / "unexpected.tres").write_bytes(b"extra")
            if self.fault == "revert_sidecar":
                (self.workspace / "unexpected.gd.uid").write_bytes(b"uid://extra")
        elif name == "transaction_revert":
            if self.fault == "revert":
                return {"result": {"structuredContent": data}}
            for path in self.workspace.rglob("*"):
                if path.is_file() and path not in self.baseline and self.fault != "revert_sidecar":
                    path.unlink()
            for path, blob in self.baseline.items():
                path.write_bytes(blob)
        elif name == "scene_close" and self.fault == "close_write":
            (self.workspace / "plain.tscn").write_bytes(b"changed")
        return {"result": {"structuredContent": data}}

    def close(self):
        self.closed = True
        golden = json.loads((gates.DIFFERENTIAL_ROOT / "golden" / self.case["id"] / "result.json").read_text())
        self.log.write_text("\n".join(golden["log"]))
        if self.fault == "log":
            self.log.write_text("ERROR: unexpected diagnostic\n")
        elif self.fault == "known_log":
            self.log.write_text('ERROR: Condition "!common_parent" is true. Continuing.\n')
        elif self.fault == "missing_log":
            self.log.write_text("\n".join(golden["log"][:-1]))
        elif self.fault == "extra_log":
            self.log.write_text("\n".join(golden["log"] + golden["log"][:1]))
        elif self.fault == "cyclic_cleanup":
            self.log.write_text("")
        elif self.fault == "restart":
            self.log.write_text("the sandbox stopped responding (exit code 1); draining its job\n")
        return 1 if self.fault == "shutdown" else 0


class DifferentialGateTests(unittest.TestCase):
    def run_case(self, fault=None, cid="plain-add-node"):
        data = reference.load_cases()
        case = next(c for c in data["cases"] if c["id"] == cid)
        index = json.loads((gates.DIFFERENTIAL_ROOT / "golden/index.json").read_text())
        rules = gates.rah_diff.load_expected_differences(known_ids=gates.DIFFERENTIAL_DECISIONS)
        clients, dumps = [], []
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)

            def start(cfg, project, data_root, session):
                client = Client(project, data_root.parent, case, fault)
                clients.append(client)
                return client

            def dump(stock, declaration, imported, files, work, env, *more):
                dumps.append((work.name, set(files)))
                if fault == "dump_failed":
                    return None, "private diagnostic"
                doc = json.loads((gates.DIFFERENTIAL_ROOT / "golden" / cid / work.parent.name / "dump.json").read_text())
                if fault == "structure" and work.name == "rah":
                    doc["files"][case["scene"]]["unexpected"] = True
                if fault == "stale_dump" and work.name == "stock":
                    doc["files"][case["scene"]]["unexpected"] = True
                return doc, ""

            with patch.object(gates, "start_client", side_effect=start), \
                    patch.object(gates, "initialize"), patch.object(reference, "dump_structures", side_effect=dump):
                outcome = gates.differential_case(SimpleNamespace(work=root), root, data, case, index, rules)
        self.assertTrue(clients[0].closed)
        names = [n for n, _ in clients[0].calls]
        self.assertIn("transaction_revert", names)
        self.assertIn("scene_close", names)
        self.assertNotIn("private diagnostic", " ".join(outcome["problems"]))
        return outcome, clients[0].calls, dumps

    def test_success_runs_both_dump_sides_and_one_undo_redo(self):
        result, calls, dumps = self.run_case(cid="plain-add-explicit-name")
        self.assertEqual(result["status"], "passed", result["problems"])
        self.assertEqual(result["matched_ids"], {"M2-OPS-D2"})
        self.assertEqual([side for side, _ in dumps], ["stock", "rah"] * 3)
        self.assertEqual(sum(name == "editor_undo" for name, _ in calls), 1)
        self.assertEqual(sum(name == "editor_redo" for name, _ in calls), 1)
        for name, args in calls:
            if name in ("node_add", "editor_undo", "editor_redo"):
                self.assertIs(args["save"], True)

    def test_every_save_label_and_structure_fail_on_uncovered_differences(self):
        for fault in ("op", "undo", "redo", "structure", "extra_file", "stale_dump", "uid", "seeded_id", "crlf", "dot_folder", "changed_sidecar", "history_extra", "history_position", "selection_extra", "selection_missing"):
            with self.subTest(fault=fault):
                result, _, _ = self.run_case(fault)
                self.assertEqual(result["status"], "failed")
                self.assertTrue(any("differs" in p or "raw bytes differ" in p or "unexpected" in p for p in result["problems"]))

    def test_external_save_only_changes_the_dirty_flag_on_edit_and_redo(self):
        rules = gates.rah_diff.load_expected_differences(known_ids=gates.DIFFERENTIAL_DECISIONS)
        cases = reference.load_cases()["cases"]
        atlas = [c for c in cases if c["operation"] in reference.TILE_SET_OPERATIONS and
                 reference.tile_history_rah(c) == "global"]
        self.assertEqual(len(atlas), 18)
        for case in atlas + [c for c in cases if c["id"] in ("resource-script-edit", "resource-dynamic-edit")]:
            cid = case["id"]
            rule = "RAH-X28" if case in atlas else "RAH-X27"
            golden = json.loads((gates.DIFFERENTIAL_ROOT / "golden" / cid / "result.json").read_text())
            for label in ("op", "undo", "redo"):
                saved = next(s["history"] for s in golden["driver"]["steps"]
                             if s["op"] == "save" and s.get("label") == label)
                state = dict(saved, unsaved=False)
                actual = {"global": state}
                result = gates.differential_history(case, label, golden, actual, rules)
                self.assertTrue(result.ok)
                self.assertEqual(result.matched_ids, set() if label == "undo" else {rule})
                state["unsaved"] = True
                with self.assertRaises(gates.DifferentialFailure):
                    gates.differential_history(case, label, golden, actual, rules)

    def test_a_refusal_must_leave_the_global_history_as_it_was(self):
        result, _, _ = self.run_case("refusal_global", "cyclic-instance-self-refused")
        self.assertEqual(result["status"], "failed")
        self.assertTrue(any("global editor history" in p for p in result["problems"]), result["problems"])
        clean, _, _ = self.run_case(None, "cyclic-instance-self-refused")
        self.assertEqual(clean["status"], "refused", clean["problems"])

    def test_selection_is_compared_after_operation_undo_and_redo(self):
        for cid in ("plain-duplicate-single", "plain-attach-script-to-two-nodes", "signals-detach-source"):
            result, calls, _ = self.run_case(cid=cid)
            self.assertEqual(result["status"], "passed", (cid, result["problems"]))
            self.assertEqual(sum(name == "editor_history" for name, _ in calls), 1 + 3, cid)
        for fault in ("selection_extra", "selection_missing"):
            result, _, _ = self.run_case(fault, "signals-detach-source")
            self.assertEqual(result["status"], "failed")
            self.assertEqual([p.split(":")[0] for p in result["problems"] if "editor selection differs" in p], ["op", "undo", "redo"], fault)

    def test_only_multi_node_script_cases_may_clear_the_selection(self):
        result, _, _ = self.run_case(cid="plain-attach-script-to-two-nodes")
        self.assertEqual(result["status"], "passed", result["problems"])
        self.assertEqual(result["matched_ids"], {"M6C-D8"})
        self.assertEqual(sorted(result["rule_counts"].values()), [3])
        # The same empty selection after detaching on a single node (RAH's old behaviour) is a difference.
        global gates_multi_node_clears
        saved = gates_multi_node_clears
        gates_multi_node_clears = saved | {"signals-detach-source"}
        try:
            result, _, _ = self.run_case(cid="signals-detach-source")
        finally:
            gates_multi_node_clears = saved
        self.assertEqual(result["status"], "failed")
        self.assertTrue(any("editor selection differs" in p for p in result["problems"]))

    def test_selection_fails_closed_without_a_reference_selection(self):
        data = reference.load_cases()
        case = next(c for c in data["cases"] if c["id"] == "plain-duplicate-single")
        index = json.loads((gates.DIFFERENTIAL_ROOT / "golden/index.json").read_text())
        golden = gates.differential_golden(gates.DIFFERENTIAL_ROOT / "golden", case, index)
        actual = {"selection": ["Sprite2D2"]}
        with self.assertRaisesRegex(RuntimeError, "editor selection unavailable"):
            gates.differential_selection(case, "op", golden, {}, [])
        broken = copy.deepcopy(golden)
        del next(s for s in broken["driver"]["steps"] if s["op"] == "save" and s.get("label") == "op")["selection"]
        with self.assertRaisesRegex(RuntimeError, "reference selection unavailable"):
            gates.differential_selection(case, "op", broken, actual, [])

    def test_every_scene_case_golden_records_the_selection(self):
        data = reference.load_cases()
        checked = 0
        for case in data["cases"]:
            if case.get("tier0") or case["operation"] in reference.FILE_OPERATIONS or case["expected"] != "ok":
                continue
            golden = json.loads((gates.DIFFERENTIAL_ROOT / "golden" / case["id"] / "result.json").read_text())
            for label in ("op", "undo", "redo") if case.get("undo_redo") else ("op",):
                step = next(s for s in golden["driver"]["steps"] if s["op"] == "save" and s.get("label") == label)
                self.assertIsInstance(step.get("selection"), list, (case["id"], label))
                self.assertEqual(step["selection"], sorted(step["selection"]), (case["id"], label))
                checked += 1
        self.assertGreater(checked, 300)

    def test_revert_includes_sidecars_and_close_must_preserve_baseline(self):
        for fault in ("revert", "revert_sidecar", "close_write"):
            with self.subTest(fault=fault):
                result, _, _ = self.run_case(fault)
                self.assertEqual(result["status"], "failed")
                self.assertTrue(any("baseline" in p or "revert bytes" in p for p in result["problems"]))

    def test_refusal_requires_error_reason_history_and_unchanged_bytes(self):
        cid = "inherited-delete-root-refused"
        result, calls, dumps = self.run_case(cid=cid)
        self.assertEqual(result["status"], "refused", result["problems"])
        self.assertEqual(result["matched_ids"], {"M2-OPS-D4"})
        self.assertFalse(dumps)
        self.assertFalse(any(n in ("editor_undo", "editor_redo") for n, _ in calls))
        for fault in ("refusal_code", "refusal_reason", "refusal_history", "refusal_write", "refusal_live", "refusal_reparent", "refusal_unsaved"):
            with self.subTest(fault=fault):
                result, _, _ = self.run_case(fault, cid)
                self.assertEqual(result["status"], "failed")

    def test_only_noop_skips_undo(self):
        result, calls, dumps = self.run_case(cid="unique-same-name-noop")
        self.assertEqual(result["status"], "passed", result["problems"])
        self.assertEqual(len(dumps), 2)
        self.assertFalse(any(n in ("editor_undo", "editor_redo") for n, _ in calls))
        self.assertEqual(self.run_case("history_extra", "unique-same-name-noop")[0]["status"], "failed")
        result, calls, dumps = self.run_case(cid="unique-name-collision-normalized")
        self.assertEqual(result["status"], "passed", result["problems"])
        self.assertEqual(len(dumps), 6)
        self.assertTrue(any(n == "editor_undo" for n, _ in calls))

    def test_shutdown_logs_are_checked_and_e19_is_narrow(self):
        for fault in ("log", "shutdown", "restart", "timeout", "dump_failed"):
            result, _, _ = self.run_case(fault)
            self.assertEqual(result["status"], "failed")
        self.assertEqual(self.run_case("known_log")[0]["status"], "failed")
        self.assertEqual(self.run_case(cid="nodepaths-delete-target")[0]["status"], "passed")
        for fault in ("missing_log", "extra_log"):
            self.assertEqual(self.run_case(fault, "nodepaths-delete-target")[0]["status"], "failed")
        self.assertTrue(gates.problem_lines('ERROR: Condition "!common_parent" is true. Returning: 0'))
        self.assertTrue(gates.problem_lines('ERROR: Parameter "other_parent" is null.'))

    def test_missing_stock_fails_before_launch(self):
        with tempfile.TemporaryDirectory() as folder, patch.object(gates, "record") as record, \
                patch.object(gates, "start_client") as start:
            gates.gate_differential(SimpleNamespace(work=Path(folder)), Path(folder))
            self.assertFalse(record.call_args.args[1])
            self.assertIn("stock console binary missing", record.call_args.args[2])
            start.assert_not_called()

    def test_cyclic_cleanup_uses_only_observed_log_differences(self):
        for cid in ("cyclic-instance-self-refused", "cyclic-instance-ancestor-refused"):
            result, _, _ = self.run_case("cyclic_cleanup", cid)
            self.assertEqual(result["status"], "refused", result["problems"])
            self.assertEqual(result["matched_ids"], {"E20"})
            self.assertEqual(list(result["rule_counts"].values()), [1])
            unchanged, _, _ = self.run_case(cid=cid)
            self.assertEqual(unchanged["status"], "refused", unchanged["problems"])
            self.assertFalse(unchanged["rule_counts"])
            for fault in ("log", "extra_log"):
                self.assertEqual(self.run_case(fault, cid)[0]["status"], "failed")

    def test_preparation_is_identical_and_broken_scenes_are_nodes_only(self):
        data = reference.load_cases()
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            for cid in ("plain-add-node", "animated-rename-sprite-autorename-off", "casing-add-node2d-snake"):
                case = next(c for c in data["cases"] if c["id"] == cid)
                stock = reference.fresh_project(data, root / cid / "stock")
                rah = reference.fresh_project(data, root / cid / "rah")
                reference.prepare_project(data, case, stock)
                actual = gates.differential_prepare(data, case, rah)
                self.assertEqual(reference.project_files(stock), actual)
                self.assertFalse(any("gate_broken_" in p for p in actual))
                plugin = rah / "addons/rah_ct/plugin.gd"
                before = plugin.read_bytes()
                self.assertIn(b'add_custom_type("EditorGateThingy"', before)
                self.assertIn(b'remove_custom_type("EditorGateThingy")', before)
                gates.nodes_prepare_fixture(rah)
                self.assertEqual(plugin.read_bytes(), before)
                self.assertTrue((rah / "gate_broken_base.tscn").is_file())
                self.assertTrue((rah / "gate_broken_child.tscn").is_file())

    def test_every_entry_needs_observed_use_even_with_shared_decision_id(self):
        used = gates.rah_diff.ExpectedDifference("M2-OPS-D2", "*", "res://*", re.compile("^/actions$"))
        stale = gates.rah_diff.ExpectedDifference("M2-OPS-D2", "never", "res://*", re.compile("^/actions$"))
        outcome = dict(id="case", operation="add", status="passed", problems=[],
                       matched_ids={"M2-OPS-D2"}, rule_counts={used: 1})
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "stock").mkdir()
            (root / "stock" / gates.CONSOLE_EXE).touch()
            with patch.object(gates.rah_diff, "load_expected_differences", return_value=[used, stale]), \
                    patch.object(gates, "differential_case", return_value=outcome), \
                    patch.object(gates, "differential_file_case", return_value=outcome), \
                    patch.object(gates, "differential_safety", return_value=[]), \
                    patch.object(gates, "differential_animation_guards", return_value=[]), \
                    patch.object(gates, "differential_art_guards", return_value=[]), \
                    patch.object(gates, "differential_tile_guards", return_value=[]), \
                    patch("builtins.print"), \
                    patch.object(gates, "record") as record:
                gates.gate_differential(SimpleNamespace(work=root), root)
            self.assertFalse(record.call_args.args[1])
            self.assertIn("unused expected differences: M2-OPS-D2 (never)", record.call_args.args[2])

    def test_patching_a_new_name_never_deletes_submodule_globals(self):
        from gates import differential
        name = "concurrent"
        self.assertNotIn(name, vars(gates))
        original = vars(differential)[name]
        with patch.object(gates, name, "patched", create=True):
            self.assertEqual(vars(differential)[name], "patched")
        self.assertNotIn(name, vars(gates))
        self.assertIs(vars(differential)[name], original)
        # An existing name is restored everywhere it was patched.
        shared = gates.differential_prepare
        with patch.object(gates, "differential_prepare", "patched"):
            self.assertEqual(differential.differential_prepare, "patched")
        self.assertIs(differential.differential_prepare, shared)

    def test_snapshot_includes_sidecars_hidden_files_and_nested_cache_names(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            for rel in ("script.gd.uid", "image.png.import", ".hidden/data", "nested/.godot/data", ".godot/cache"):
                path = root / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b"fixture")
            files = reference.project_files(root)
            self.assertEqual(set(files), {"res://script.gd.uid", "res://image.png.import", "res://.hidden/data", "res://nested/.godot/data"})
            (root / "script.gd.uid").write_bytes(b"changed")
            (root / ".hidden/data").unlink()
            changed, deleted = reference.changed_files(reference.project_files(root), files)
            self.assertEqual(set(changed), {"res://script.gd.uid"})
            self.assertEqual(deleted, ["res://.hidden/data"])

    def test_diagnostic_normalization_preserves_severity_order_and_duplicates(self):
        before = 'WARNING: res://one.tscn object 0xABC\nERROR: res://two.tscn\nERROR: res://two.tscn\n'
        after = 'WARNING: res://different.tscn object 0xDEF\nERROR: res://other.tscn\nERROR: res://other.tscn\n'
        self.assertEqual(reference.diagnostic_lines(before), reference.diagnostic_lines(after))
        self.assertNotEqual(reference.diagnostic_lines(before), reference.diagnostic_lines(after)[:-1])

    def test_golden_metadata_and_reviewed_policies_fail_closed(self):
        data = reference.load_cases()
        index = json.loads((gates.DIFFERENTIAL_ROOT / "golden/index.json").read_text())
        self.assertEqual(len(data["cases"]), 435)
        for case in data["cases"]:
            gates.differential_golden(gates.DIFFERENTIAL_ROOT / "golden", case, index)
        case = next(c for c in data["cases"] if c["id"] == "plain-add-explicit-name")
        golden = gates.differential_golden(gates.DIFFERENTIAL_ROOT / "golden", case, index)
        actual = {"actions": ["Create Node"], "position": 0, "unsaved": False}
        self.assertFalse(gates.differential_history(case, "op", golden, actual, []).ok)
        broken = copy.deepcopy(golden)
        next(s for s in broken["driver"]["steps"] if s["op"] == "save")["history"]["actions"] = ["one"]
        with self.assertRaisesRegex(RuntimeError, "undo contract"):
            gates.differential_history(case, "op", broken, actual, [])
        changed = copy.deepcopy(case)
        changed["arguments"]["name"] = "Different"
        with self.assertRaisesRegex(RuntimeError, "metadata"):
            gates.differential_golden(gates.DIFFERENTIAL_ROOT / "golden", changed, index)
        broken_index = copy.deepcopy(index)
        broken_index["cases"][case["id"]]["problems"] = ["stale"]
        with self.assertRaisesRegex(RuntimeError, "metadata"):
            gates.differential_golden(gates.DIFFERENTIAL_ROOT / "golden", case, broken_index)

    def test_animation_key_cases_translate_and_guards_match_reasons(self):
        data = reference.load_cases()
        index = json.loads((gates.DIFFERENTIAL_ROOT / "golden/index.json").read_text())
        operations = reference.ANIMATION_OPERATIONS
        for operation in operations:
            cases = [c for c in data["cases"] if c["operation"] == operation]
            self.assertTrue([c for c in cases if c["expected"] == "ok" and c["undo_redo"]], operation)
            self.assertTrue([c for c in cases if c["expected"] != "ok"], operation)
            for case in cases:
                self.assertEqual(gates.differential_tool(case), operation)
                steps = reference.reference_steps(data, case)["steps"]
                names = [s["op"] for s in steps]
                self.assertEqual(names.count(operation), 1, case["id"])
                self.assertEqual(names.count("animation_edit"), 1, case["id"])
                # The panel is aimed at the player before anything is selected or keyed.
                self.assertLess(names.index("animation_edit"), names.index(operation))
                step = steps[names.index(operation)]
                self.assertEqual((step["player"], step["animation"]), (case["arguments"]["player"], case["arguments"]["animation"]))
                if operation == "animation_key_insert":
                    self.assertEqual(step["nodes"], case["arguments"]["nodes"])
                    for key in ("reset", "bezier"):
                        self.assertEqual(key in step, key in case["arguments"])
                golden = gates.differential_golden(gates.DIFFERENTIAL_ROOT / "golden", case, index, data)
                guards = [s["guard"] for s in golden["driver"]["steps"] if s.get("status") == "refused" and "guard" in s]
                # Every animation refusal is a RAH guard (the panel has no dialog that refuses), named as RAH reports it.
                if case["expected"] != "ok":
                    self.assertEqual(guards, [case.get("expected_reason") or case["expected"]], case["id"])
                else:
                    self.assertEqual(guards, [], case["id"])
        # A case that answers the dialog without a dialog must pin the editor setting that the editor then uses.
        for case in data["cases"]:
            if case["operation"] == "animation_key_insert" and case["expected"] == "ok" and "reset" in case["arguments"]:
                result = json.loads((gates.DIFFERENTIAL_ROOT / "golden" / case["id"] / "result.json").read_text())
                insert = next(s for s in result["driver"]["steps"] if s["op"] == "animation_key_insert")
                if not insert.get("dialog"):
                    self.assertEqual(case.get("editor_settings", {}).get("editors/animation/default_create_reset_tracks"),
                                     case["arguments"]["reset"], case["id"])
        rules = rah_diff.load_expected_differences(known_ids=gates.DIFFERENTIAL_DECISIONS)
        for decision in ("M6C-D9", "M6C-D10", "M6C-D11", "M6C-D12"):
            self.assertTrue([r for r in rules if r.id == decision], decision)

    def test_inexact_overlap_cases_are_refused_guards_under_their_decisions(self):
        data = reference.load_cases()
        cases = {c["id"]: c for c in data["cases"]}
        index = json.loads((gates.DIFFERENTIAL_ROOT / "golden/index.json").read_text())
        rules = rah_diff.load_expected_differences(known_ids=gates.DIFFERENTIAL_DECISIONS)
        expected = {
            "keys-insert-near-key-refused": ("animation_key_insert", "M6C-D10", False),
            "keys-insert-near-key-overwrite-refused": ("animation_key_insert", "M6C-D10", True),
            "keys-move-near-key-refused": ("animation_key_move", "M6C-D12", False),
            "keys-move-near-key-overwrite-refused": ("animation_key_move", "M6C-D12", True),
            "keys-move-shadowed-near-key-refused": ("animation_key_move", "M6C-D12", False),
            "keys-move-shadowed-near-key-overwrite-refused": ("animation_key_move", "M6C-D12", True),
        }
        for cid, (operation, decision, overwrite) in expected.items():
            with self.subTest(case=cid):
                case = cases[cid]
                self.assertEqual(case["operation"], operation)
                self.assertEqual(case["scene"], "res://keys_near.tscn")
                self.assertEqual(case["expected"], "conflict")
                self.assertEqual(case["expected_reason"], "inexact_overlap")
                self.assertFalse(case["undo_redo"])
                self.assertEqual(case["arguments"].get("overwrite", False), overwrite)
                golden = gates.differential_golden(gates.DIFFERENTIAL_ROOT / "golden", case, index, data)
                steps = [s for s in golden["driver"]["steps"] if s.get("status") == "refused"]
                self.assertEqual([s["guard"] for s in steps], ["inexact_overlap"])
                # The reference records the guard without running the stock handler; the decision covers its /guard line.
                owners = [r for r in rules if r.matches(cid, "res://keys_near.tscn", "/guard")]
                self.assertEqual({r.id for r in owners}, {decision})
        self.assertTrue((gates.REPO / "tests/fixtures/differential/keys_near.tscn").is_file())

    def test_scene_operation_cases_translate_and_guards_match_reasons(self):
        data = reference.load_cases()
        index = json.loads((gates.DIFFERENTIAL_ROOT / "golden/index.json").read_text())
        operations = ("duplicate", "change_type", "save_branch", "attach_script", "detach_script")
        for operation in operations:
            cases = [c for c in data["cases"] if c["operation"] == operation]
            self.assertTrue([c for c in cases if c["expected"] == "ok" and c["undo_redo"]], operation)
            self.assertTrue([c for c in cases if c["expected"] != "ok"], operation)
            for case in cases:
                steps = reference.reference_steps(data, case)["steps"]
                step = next(s for s in steps if s["op"] == operation)
                self.assertEqual([s["op"] for s in steps].count(operation), 1)
                if operation == "save_branch":
                    self.assertEqual(step["path"], case["arguments"]["path"])
                golden = gates.differential_golden(gates.DIFFERENTIAL_ROOT / "golden", case, index, data)
                guards = [s["guard"] for s in golden["driver"]["steps"] if s.get("status") == "refused" and "guard" in s]
                if guards:
                    # The reference's guard names the refusal RAH must report (reason, else error code).
                    self.assertEqual(guards, [case.get("expected_reason") or case["expected"]], case["id"])
        rules = rah_diff.load_expected_differences(known_ids=gates.DIFFERENTIAL_DECISIONS)
        guarded = [c for c in data["cases"] if c["operation"] in operations and c["expected"] != "ok"
                   and any(s.get("guard") for s in json.loads((gates.DIFFERENTIAL_ROOT / "golden" / c["id"] / "result.json").read_text())["driver"]["steps"])]
        self.assertGreaterEqual(len(guarded), 14)
        for case in guarded:
            comparison = rah_diff.compare_structures({"guard": case.get("expected_reason") or case["expected"]},
                                                     {"guard": "rah_refuses_" + (case.get("expected_reason") or case["expected"])},
                                                     case=case["id"], file=case["scene"], expected=rules)
            self.assertTrue(comparison.ok, case["id"])
            self.assertTrue(comparison.matched_entries, case["id"])


class FileClient:
    """A fake sandbox for a file-operation case: applies the golden when the tool is called."""

    def __init__(self, project, work, case, fault):
        data = reference.load_cases()
        self.workspace = reference.fresh_project(data, work / "workspace", case)
        for path, blob in reference.project_files(project).items():
            target = self.workspace / path.removeprefix("res://")
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(blob)
        self.baseline = {p: p.read_bytes() for p in self.workspace.rglob("*") if p.is_file()}
        self.case, self.fault = case, fault
        self.golden = json.loads((gates.DIFFERENTIAL_ROOT / "golden" / case["id"] / "result.json").read_text())
        self.snapshot = next((s for s in self.golden["driver"]["steps"] if s["op"] == "snapshot" and s["status"] == "done"), {})
        self.calls, self.closed, self.stderr = [], False, []
        self.transactions = 0
        self.operated = False
        self.log = work / "data/workspaces/project/gate-differential/logs/editor.log"
        self.log.parent.mkdir(parents=True)
        self.log.write_text("")

    def scenes(self):
        main = {"path": "res://main.tscn", "unsaved": False, "current": True}
        if self.operated and self.snapshot:
            scenes = copy.deepcopy(self.snapshot["scenes"])
        elif self.case["scene"] and self.case["scene"] != "res://main.tscn":
            scenes = [dict(main, current=False), {"path": self.case["scene"], "unsaved": False, "current": True}]
        else:
            scenes = [main]
        if self.fault == "scenes" and self.operated:
            scenes[0]["unsaved"] = not scenes[0]["unsaved"]
        return scenes

    def request(self, method, params, timeout):
        name, args = params["name"], params["arguments"]
        self.calls.append((name, args))
        data = {}
        if name == "host_info":
            data = {"ready": True, "project": {"path": str(self.workspace)}}
        elif name == "scene_list_open":
            data = {"scenes": self.scenes()}
        elif name == "transaction_list":
            data = {"transactions": [{"id": i + 1} for i in range(self.transactions)]}
        elif name == "editor_history":
            data = copy.deepcopy(self.snapshot.get("history", {"actions": [], "position": -1, "unsaved": False}))
            if self.fault == "history":
                data["position"] += 1
        elif name == self.case["operation"]:
            self.operated = True
            if self.case["expected"] != "ok":
                if self.fault == "refusal_write":
                    (self.workspace / "main.tscn").write_bytes(b"changed")
                if self.fault == "refusal_transaction":
                    self.transactions += 1
                return {"result": {"isError": True, "details": {
                    "code": "wrong" if self.fault == "refusal_code" else self.case["expected"],
                    "reason": "wrong" if self.fault == "refusal_reason" else self.case.get("expected_reason")}}}
            folder = gates.DIFFERENTIAL_ROOT / "golden" / self.case["id"] / "op"
            label = self.golden["labels"]["op"]
            for path in label["files"]:
                blob = (folder / reference.golden_name(path)).read_bytes()
                if self.fault == "bytes" and path.endswith(".tscn"):
                    blob += b"\n; unexpected change\n"
                if self.fault == "binary" and path.endswith(".png"):
                    blob += b"x"
                target = self.workspace / path.removeprefix("res://")
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(blob)
            for path in label["deleted"]:
                if self.fault != "kept_file":
                    (self.workspace / path.removeprefix("res://")).unlink()
            if self.fault == "extra_file":
                (self.workspace / "unexpected.gd").write_bytes(b"extra")
            self.transactions += 1
            data = {"transaction": {"id": self.transactions, "changed": label["files"] + label["deleted"]}}
            if self.fault == "backup_in_receipt":
                data["transaction"]["changed"].append("res://art/hero_copy.png.import~RF38099194.TMP")
            if self.fault == "omitted_path":
                data["transaction"]["changed"].pop()
            if self.fault == "repeated_path":
                data["transaction"]["changed"].append(label["files"][0])
            if self.fault == "no_transaction":
                data = {"transaction": None}
        elif name == "transaction_revert":
            if self.fault == "revert":
                return {"result": {"structuredContent": data}}
            for path in list(self.workspace.rglob("*")):
                if path.is_file() and path not in self.baseline:
                    path.unlink()
            for path, blob in self.baseline.items():
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(blob)
        return {"result": {"structuredContent": data}}

    def close(self):
        self.closed = True
        lines = self.golden["log"] + (["ERROR: unexpected"] if self.fault == "log" else [])
        self.log.write_text("\n".join(lines))
        return 0


class FileDifferentialGateTests(unittest.TestCase):
    def run_case(self, fault=None, cid="files-move-texture-with-import"):
        data = reference.load_cases()
        case = next(c for c in data["cases"] if c["id"] == cid)
        index = json.loads((gates.DIFFERENTIAL_ROOT / "golden/index.json").read_text())
        rules = gates.rah_diff.load_expected_differences(known_ids=gates.DIFFERENTIAL_DECISIONS)
        clients, dumps = [], []
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)

            def start(cfg, project, data_root, session):
                client = FileClient(project, data_root.parent, case, fault)
                clients.append(client)
                return client

            def dump(stock, declaration, imported, files, work, env, case_argument=None, deleted=()):
                dumps.append((work.name, set(files), tuple(deleted)))
                self.assertEqual(case_argument["id"], cid)
                return json.loads((gates.DIFFERENTIAL_ROOT / "golden" / cid / "op" / "dump.json").read_text()), ""

            with patch.object(gates, "start_client", side_effect=start), \
                    patch.object(gates, "initialize"), patch.object(reference, "dump_structures", side_effect=dump):
                outcome = gates.differential_file_case(SimpleNamespace(work=root), root, data, case, index, rules)
        self.assertTrue(clients[0].closed)
        self.assertIn("transaction_revert", [n for n, _ in clients[0].calls])
        return outcome, clients[0].calls, dumps

    def test_move_with_sidecars_compares_created_changed_and_removed_files(self):
        result, calls, dumps = self.run_case()
        self.assertEqual(result["status"], "passed", result["problems"])
        self.assertEqual([side for side, _, _ in dumps], ["stock", "rah"])
        self.assertEqual(dumps[0][2], ("res://art/hero.png", "res://art/hero.png.import"))
        self.assertFalse(any(n in ("editor_undo", "editor_redo") for n, _ in calls))
        self.assertFalse(any(n.startswith("node_") for n, _ in calls))

    def test_duplicate_requires_exact_receipt_paths_even_with_clean_files(self):
        case = "files-duplicate-texture-with-import"
        clean, _, _ = self.run_case(cid=case)
        self.assertEqual(clean["status"], "passed", clean["problems"])
        for fault in ("backup_in_receipt", "omitted_path", "repeated_path"):
            with self.subTest(fault=fault):
                result, _, _ = self.run_case(fault, case)
                self.assertEqual(result["status"], "failed")
                self.assertIn("duplicate transaction paths differ from golden", result["problems"])

    def test_every_difference_in_the_whole_project_fails(self):
        for fault in ("bytes", "binary", "kept_file", "extra_file", "scenes", "history", "no_transaction", "revert", "log"):
            with self.subTest(fault=fault):
                result, _, _ = self.run_case(fault)
                self.assertEqual(result["status"], "failed")

    def test_open_scene_case_compares_tabs_and_paths(self):
        result, calls, _ = self.run_case(cid="files-rename-open-scene")
        self.assertEqual(result["status"], "passed", result["problems"])
        self.assertIn(("scene_open", {"path": "res://main.tscn"}), calls)
        self.assertEqual(self.run_case("scenes", "files-rename-open-scene")[0]["status"], "failed")

    def test_refusals_need_code_reason_and_untouched_project(self):
        result, calls, dumps = self.run_case(cid="files-delete-referenced-refused")
        self.assertEqual(result["status"], "refused", result["problems"])
        self.assertEqual(result["matched_ids"], {"M6C-D7"})
        self.assertFalse(dumps)
        for fault in ("refusal_code", "refusal_reason", "refusal_write", "refusal_transaction"):
            with self.subTest(fault=fault):
                self.assertEqual(self.run_case(fault, "files-delete-referenced-refused")[0]["status"], "failed")
        natural = self.run_case(cid="files-rename-exists-refused")[0]
        self.assertEqual(natural["status"], "refused", natural["problems"])
        self.assertFalse(natural["matched_ids"])

    def test_only_the_selected_folder_rename_has_a_reference_log_line(self):
        data = reference.load_cases()
        logged = {}
        for case in data["cases"]:
            if case["operation"] in reference.FILE_OPERATIONS:
                log = json.loads((gates.DIFFERENTIAL_ROOT / "golden" / case["id"] / "result.json").read_text())["log"]
                if log:
                    logged[case["id"]] = log
        line = ['ERROR: Condition "da.is_null()" is true. Returning: false']
        self.assertEqual(logged, {"files-rename-folder": line, "files-rename-sibling-addon-with-bridge": line})

    def test_file_cases_translate_and_golden_metadata_matches(self):
        data = reference.load_cases()
        index = json.loads((gates.DIFFERENTIAL_ROOT / "golden/index.json").read_text())
        cases = [c for c in data["cases"] if c["operation"] in reference.FILE_OPERATIONS]
        self.assertEqual(len(cases), 90)
        self.assertEqual({c["fixture"] for c in cases}, {"tests/fixtures/files"})
        self.assertEqual({c["operation"] for c in cases}, set(reference.FILE_OPERATIONS))
        for operation in reference.FILE_OPERATIONS:
            group = [c for c in cases if c["operation"] == operation]
            self.assertTrue([c for c in group if c["expected"] == "ok"], operation)
            self.assertTrue([c for c in group if c["expected"] != "ok"], operation)
        for case in cases:
            steps = reference.reference_steps(data, case)["steps"]
            self.assertEqual([s["op"] for s in steps].count(case["operation"]), 1)
            self.assertEqual(steps[-1], {"op": "snapshot", "label": "op"})
            self.assertEqual(case["undo_redo"], False)
            golden = gates.differential_golden(gates.DIFFERENTIAL_ROOT / "golden", case, index, data)
            guards = [s["guard"] for s in golden["driver"]["steps"] if s.get("status") == "refused" and "guard" in s]
            if guards:
                self.assertEqual(guards, [case.get("expected_reason") or case["expected"]], case["id"])
            if case["expected"] == "ok":
                label = golden["labels"]["op"]
                self.assertTrue(label["files"] or label["deleted"], case["id"])
                self.assertEqual(sorted(label["deleted"]), label["deleted"])
                self.assertFalse(set(label["files"]) & set(label["deleted"]), case["id"])
                for path in label["deleted"]:
                    self.assertIn(path, reference.project_files(reference.fixture_root(data, case)), case["id"])
        rules = rah_diff.load_expected_differences(known_ids=gates.DIFFERENTIAL_DECISIONS)
        guarded = [c for c in cases if any(s.get("guard") for s in json.loads((gates.DIFFERENTIAL_ROOT / "golden" / c["id"] / "result.json").read_text())["driver"]["steps"])]
        self.assertGreaterEqual(len(guarded), 36)
        for case in guarded:
            reason = case.get("expected_reason") or case["expected"]
            comparison = rah_diff.compare_structures({"guard": reason}, {"guard": "rah_refuses_" + reason},
                                                     case=case["id"], file=gates.FILE_CASE_LABEL, expected=rules)
            self.assertTrue(comparison.ok and comparison.matched_entries, case["id"])

    def test_translated_steps_carry_the_tool_arguments(self):
        data = reference.load_cases()
        case = next(c for c in data["cases"] if c["id"] == "files-move-two-items-new-folder")
        steps = reference.reference_steps(data, case)["steps"]
        self.assertEqual(steps[1], {"op": "file_move", "paths": ["res://scripts/hud.gd", "res://ui/hud.tscn"],
                                    "to": "res://hud", "create_folder": True})
        opened = next(c for c in data["cases"] if c["id"] == "files-rename-open-scene")
        self.assertEqual([s["op"] for s in reference.reference_steps(data, opened)["steps"]], ["settings", "open", "file_rename", "snapshot"])
        self.assertEqual([s["op"] for s in steps], ["settings", "file_move", "snapshot"])


class SafetyClient:
    """A stand-in sandbox for the rollback suite: what a correct pipeline does, with one fault at a time."""

    def __init__(self, project, work, fault):
        self.workspace = work / "workspace"
        shutil.copytree(project, self.workspace)
        self.fault = fault
        self.closed = False
        self.stderr = []
        self.scenes = []
        self.value = 0
        self.injected = set()
        self.disturb = False
        self.transactions = 0
        self.initial = None

    def files(self):
        return {p.relative_to(self.workspace).as_posix(): p.read_bytes() for p in self.workspace.rglob("*") if p.is_file()}

    def local(self, path):
        return self.workspace / path.removeprefix("res://")

    def error(self, code, **details):
        return {"result": {"isError": True, "details": {"code": code, **details}}}

    def request(self, method, params, timeout=0):
        name, args = params["name"], params["arguments"]
        data = {}
        if name == "host_info":
            data = {"ready": True, "project": {"path": str(self.workspace)}}
        elif name == "transaction_list":
            data = {"transactions": [{"id": i + 1} for i in range(self.transactions)]}
        elif name == "scene_open":
            self.scenes = [{"path": args["path"], "unsaved": False, "current": True}]
        elif name == "scene_list_open":
            data = {"scenes": [dict(s) for s in self.scenes]}
        elif name == "node_set_property":
            self.scenes[0]["unsaved"] = True
            self.value = args["value"]
        elif name == "node_get_property":
            data = {"value": self.value}
        elif name == "scene_save":
            self.scenes[0]["unsaved"] = False
            self.local(args["path"]).write_bytes(self.local(args["path"]).read_bytes() + b"; saved\n")
            self.transactions += 1
        elif name == "rah_test_inject":
            if args["point"] == "clear":
                self.injected.clear()
                self.disturb = False
            else:
                self.injected.add(args["point"])
                self.disturb = self.disturb or args["point"] == "disturb_restore"
        elif name == "rah_test_write":
            self.local(args["path"]).parent.mkdir(parents=True, exist_ok=True)
            self.local(args["path"]).write_bytes(args["text"].encode())
            self.transactions += 1
        elif name in ("file_rename", "file_move", "file_duplicate"):
            return self.file_operation(name, args)
        elif name == "file_list":
            files = [{"path": "res://" + path, "import_valid": self.fault != "invalid_import"}
                     for path in self.files() if Path(path).match(args["pattern"])
                     and (not path.endswith(".import") or self.fault == "indexed_sidecar")]
            data = {"files": files * 2 if self.fault == "duplicate_entry" else files}
        elif name == "transaction_revert":
            if any(s["unsaved"] for s in self.scenes) and not args.get("discard"):
                return self.error("unsaved")
            if self.initial is not None:
                for path in list(self.files()):
                    if self.fault == "orphan_import" and "id" in args and path.endswith("hero_copy.png.import"):
                        continue
                    if path not in self.initial:
                        (self.workspace / path).unlink()
                for path, blob in self.initial.items():
                    (self.workspace / path).write_bytes(blob)
            self.scenes = [s for s in self.scenes if self.local(s["path"]).is_file()]
        elif name == "scene_close":
            self.scenes = [s for s in self.scenes if s["path"] != args["path"]]
        return {"result": {"structuredContent": data}}

    def file_operation(self, name, args):
        if self.initial is None:
            self.initial = self.files()
        before = self.files()
        scene = self.scenes[0] if self.scenes else None
        if name == "file_rename" and args["path"] == "res://data/stats.tres":
            return {"result": {"structuredContent": {
                "unrewritten_references": [{"file": "res://scripts/loader.gd", "path": args["path"], "spelling": "../data/stats.tres", "line": 4}],
                "unrewritten_references_scan": {"incomplete": self.fault != "scan_complete", "skipped_files": ["res://bulk/log.txt"],
                                                "skipped_total": 1, "limits": {"max_file_bytes": 1024 * 1024}}}}}
        injected = self.injected & {"after_dock", "after_handler"}
        self.injected -= {"after_dock", "after_handler"}
        if name == "file_duplicate":
            moved, renamed = {}, []
            target = self.local(args["to"])
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(self.local(args["path"]).read_bytes())
            self.local(args["to"] + ".import").write_bytes(b"texture")
        elif name == "file_move" and args["paths"] == ["res://stale/src/item.txt"]:
            moved = {"res://stale/src/item.txt": "res://stale/dst/item.txt"}
            self.local("res://stale/dst/item.txt").write_bytes(self.local("res://stale/src/item.txt").read_bytes())
            self.local("res://stale/src/item.txt").unlink()
            renamed = []
        else:
            old = args["path"] if name == "file_rename" else args["paths"][0]
            new = "res://" + ("game.tscn" if name == "file_rename" else "legacy/main.tscn")
            moved = {old: new}
            self.local(new).parent.mkdir(parents=True, exist_ok=True)
            self.local(new).write_bytes(self.local(old).read_bytes())
            self.local(old).unlink()
            renamed = []
            if scene and scene["path"] == old:
                scene["path"] = new
                renamed = [{"from": old, "to": new}]
        if not injected:
            self.transactions += 1
            return {"result": {"structuredContent": {"scenes": {"renamed": renamed}, "transaction": {"id": self.transactions}}}}
        # The call failed after the dock moved files: roll back.
        for path in list(self.files()):
            if path not in before:
                (self.workspace / path).unlink()
        for path, blob in before.items():
            if self.fault == "bytes" and path == "stale/dst/item.txt":
                continue
            (self.workspace / path).write_bytes(blob)
        details = {}
        if scene and renamed:
            if self.fault != "path":
                scene["path"] = list(moved)[0]
            if self.fault == "lost_edit":
                self.scenes.clear()
        details["stale_scenes"] = [list(moved)[0]] if scene and scene["unsaved"] and self.fault != "no_stale" else []
        if "after_dock" in injected:
            details["files"] = {} if self.fault == "no_map" else moved
            details["scenes"] = {"renamed": renamed}
        if self.disturb and self.fault != "single_pass":
            details["restore_passes"] = 2
        return self.error("file_operation_failed" if "after_dock" in injected else "invariant_failed", **details)

    def close(self):
        self.closed = True
        return 0


class SafetySuiteTests(unittest.TestCase):
    def run_suite(self, fault=None):
        data = reference.load_cases()
        clients = []
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)

            def start(cfg, project, data_root, session, **kwargs):
                client = SafetyClient(project, root, fault)
                clients.append(client)
                return client

            with patch.object(gates, "start_client", side_effect=start), patch.object(gates, "initialize"):
                problems = gates.differential_safety(SimpleNamespace(work=root), root / "gate", data)
        self.assertTrue(clients[0].closed)
        return problems

    def test_a_correct_pipeline_passes(self):
        self.assertEqual(self.run_suite(), [])

    def test_each_loss_is_reported(self):
        for fault, expected in (("lost_edit", "tab"), ("path", "original path"), ("no_stale", "stale_scenes"), ("bytes", "bytes"),
                                ("no_map", "partial move map"), ("single_pass", "second restoration pass"), ("scan_complete", "oversized"),
                                ("duplicate_entry", "single indexed texture"), ("indexed_sidecar", "single indexed texture"),
                                ("invalid_import", "single indexed texture"), ("orphan_import", "revert left changes")):
            with self.subTest(fault=fault):
                problems = self.run_suite(fault)
                self.assertTrue(problems, fault)
                self.assertTrue(any(expected in problem for problem in problems), (fault, problems))


class AnimationGuardClient:
    """A stand-in sandbox for the animation guard suite: what a correct pipeline does, with one fault at a time."""

    def __init__(self, project, work, fault):
        self.workspace = work / "workspace"
        shutil.copytree(project, self.workspace)
        self.fault = fault
        self.closed = False
        self.stderr = []
        self.scenes = [{"path": "res://plain.tscn", "unsaved": False, "current": True}]
        self.actions = []
        self.pinned = False
        self.panel_player = None
        self.edited = False
        self.undo, self.redo = [], []
        self.initial = self.files()

    def files(self):
        return {p.relative_to(self.workspace).as_posix(): p.read_bytes() for p in self.workspace.rglob("*") if p.is_file()}

    def local(self, path):
        return self.workspace / path.removeprefix("res://")

    def error(self, code, **details):
        return {"result": {"isError": True, "details": {"code": code, **details}}}

    @staticmethod
    def tweak(blob, suffix):
        """A change inside the first animation, where the gate looks for it."""
        marker = b'resource_name = "walk"\n'
        assert marker in blob
        return blob.replace(marker, marker + suffix, 1)

    def write(self, path, suffix, remember=True):
        target = self.local(path)
        before = target.read_bytes()
        if remember:
            self.undo.append((target, before))
            self.redo.clear()
        target.write_bytes(self.tweak(before, suffix))

    def refuse(self, args, reason):
        if self.fault == "wrong_reason" and reason == "external_reset":
            reason = "pinned"
        if self.fault == "refusal_mutates":
            self.write(args["scene"], b"; refused but changed\n", remember=False)
            self.actions.append("Unexpected Action")
        return self.error("not_editable", reason=reason)

    def _scene_entry(self, path):
        for s in self.scenes:
            if s["path"] == path:
                return s
        entry = {"path": path, "unsaved": False, "current": True}
        self.scenes.append(entry)
        return entry

    def key_call(self, name, args):
        scene = args["scene"]
        if args.get("reset") is True and scene == "res://keys_external_reset.tscn":
            return self.refuse(args, "external_reset")
        if self.pinned and args["player"] != self.panel_player:
            if self.fault == "pinned_not_refused":
                return {"result": {"structuredContent": {}}}
            return self.refuse(args, "pinned")
        if args["player"] == "Other":
            self.panel_player = "Other"
            self._scene_entry(scene)["unsaved"] = True
            self.actions.append("Insert Key")
            return {"result": {"structuredContent": {}}}
        self.panel_player = args["player"]
        suffix = b"; " + name.encode() + b"\n"
        if self.edited and self.fault != "lost_edit":
            suffix = b'text = "earlier edit"\n' + suffix
        if args.get("time") == 0.25:
            suffix += b"PackedFloat32Array(0, 0.25, 0.5, 1)\n"
        self.write(scene, suffix)
        if self.fault != "still_unsaved":
            self._scene_entry(scene)["unsaved"] = False
        self.edited = False
        return {"result": {"structuredContent": {}}}

    def request(self, method, params, timeout=0):
        name, args = params["name"], params["arguments"]
        data = {}
        if name == "host_info":
            data = {"ready": True, "project": {"path": str(self.workspace)}}
        elif name == "scene_open":
            for s in self.scenes:
                s["current"] = False
            entry = self._scene_entry(args["path"])
            entry["current"] = True
        elif name == "scene_list_open":
            data = {"scenes": [dict(s) for s in self.scenes]}
        elif name == "scene_close":
            self.scenes = [s for s in self.scenes if s["path"] != args["path"]]
        elif name == "scene_save":
            self._scene_entry(args["path"])["unsaved"] = False
        elif name == "node_set_property":
            self._scene_entry(args["scene"])["unsaved"] = True
            self.edited = True
        elif name == "rah_test_write":
            self.local(args["path"]).parent.mkdir(parents=True, exist_ok=True)
            self.local(args["path"]).write_bytes(args["text"].encode())
        elif name == "rah_test_animation_pin":
            self.pinned = args["pinned"] and self.fault != "pin_fails"
            data = {"pinned": self.pinned}
        elif name == "editor_history":
            target_scene = args.get("scene")
            entry = next((s for s in self.scenes if s["path"] == target_scene), None)
            data = {"actions": list(self.actions), "position": len(self.actions) - 1,
                    "unsaved": bool(entry and entry["unsaved"])}
        elif name in ("animation_key_insert", "animation_key_move", "animation_key_delete"):
            return self.key_call(name, args)
        elif name == "editor_undo":
            target, before = self.undo.pop()
            self.redo.append((target, target.read_bytes()))
            if self.fault == "undo_mismatch":
                target.write_bytes(self.tweak(before, b"; wrong\n"))
            elif self.fault == "binding_mismatch":
                target.write_bytes(before.replace(b'&"": SubResource("AnimationLibrary_keys")',
                                                  b'&"alt": SubResource("AnimationLibrary_keys")'))
            else:
                target.write_bytes(before)
        elif name == "editor_redo":
            target, after = self.redo.pop()
            self.undo.append((target, target.read_bytes()))
            target.write_bytes(after)
        elif name == "transaction_revert":
            # The session is reverted; a pinned panel is editor state that the revert does not touch.
            for path in list(self.files()):
                if path not in self.initial:
                    (self.workspace / path).unlink()
            for path, blob in self.initial.items():
                (self.workspace / path).write_bytes(blob)
            self.actions.clear()
            self.undo.clear()
            self.redo.clear()
            self.edited = False
        return {"result": {"structuredContent": data}}

    def close(self):
        self.closed = True
        return 0


class AnimationGuardSuiteTests(unittest.TestCase):
    def run_suite(self, fault=None):
        data = reference.load_cases()
        clients, starts = [], []
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)

            def start(cfg, project, data_root, session, **kwargs):
                client = AnimationGuardClient(project, root, fault)
                clients.append(client)
                starts.append(kwargs)
                return client

            with patch.object(gates, "start_client", side_effect=start), patch.object(gates, "initialize"):
                problems = gates.differential_animation_guards(SimpleNamespace(work=root), root / "gate", data)
        self.assertTrue(clients[0].closed)
        return problems, clients[0], starts[0]

    def test_a_correct_pipeline_passes_all_five_sections_with_test_tools(self):
        problems, client, kwargs = self.run_suite()
        self.assertEqual(problems, [])
        self.assertIs(kwargs.get("test_tools"), True)
        self.assertEqual(kwargs.get("env_overlay"), {"RAH_TEST_TOOLS": "1"})
        self.assertFalse(client.pinned)

    def test_each_failure_is_reported_under_its_section(self):
        for fault, expected in (("lost_edit", "unsaved edits: the earlier edit is missing"),
                                ("still_unsaved", "unsaved edits: the scene is still unsaved"),
                                ("undo_mismatch", "did not return the animation to the untouched scene"),
                                ("binding_mismatch", "did not return the animation to the untouched scene"),
                                ("wrong_reason", "external RESET: refused with reason pinned"),
                                ("refusal_mutates", "the refusal changed files"),
                                ("refusal_mutates", "a refusal changed the files or the history"),
                                ("pin_fails", "the Animation panel did not pin")):
            with self.subTest(fault=fault, expected=expected):
                problems, _, _ = self.run_suite(fault)
                self.assertTrue(any(expected in problem for problem in problems), (fault, problems))

    def test_a_failed_pinned_section_still_unpins_the_panel(self):
        problems, client, _ = self.run_suite("pinned_not_refused")
        self.assertTrue(any(problem.startswith("pinned panel:") for problem in problems), problems)
        self.assertFalse(client.pinned)

    def test_gate_reports_guard_failures_and_passes_when_clean(self):
        for guards, passed in (([], True), (["pinned panel: a refusal changed the files or the history"], False)):
            with self.subTest(guards=guards):
                data = reference.load_cases()
                used = gates.rah_diff.ExpectedDifference("M2-OPS-D2", "*", "res://*", re.compile("^/actions$"))
                outcome = dict(id="case", operation="add", status="passed", problems=[],
                               matched_ids={"M2-OPS-D2"}, rule_counts={used: 1})
                with tempfile.TemporaryDirectory() as folder:
                    root = Path(folder)
                    (root / "stock").mkdir()
                    (root / "stock" / gates.CONSOLE_EXE).touch()
                    with patch.object(gates.rah_diff, "load_expected_differences", return_value=[used]), \
                            patch.object(gates, "differential_case", return_value=outcome), \
                            patch.object(gates, "differential_file_case", return_value=outcome), \
                            patch.object(gates, "differential_safety", return_value=[]), \
                            patch.object(gates, "differential_animation_guards", return_value=guards), \
                            patch.object(gates, "differential_art_guards", return_value=[]), \
                            patch.object(gates, "differential_tile_guards", return_value=[]), \
                            patch("builtins.print"), \
                            patch.object(gates, "record") as record:
                        gates.gate_differential(SimpleNamespace(work=root), root)
                self.assertIs(record.call_args.args[1], passed)
                self.assertIn("animation guards " + ("ok" if passed else "1 problem(s)"), record.call_args.args[2])


class ArtGuardClient:
    """A stand-in sandbox for the art guard suite: what a correct pipeline does, with one fault at a time.

    The live scenes are one `world`; every command is an action of its scene's history that holds the world before and
    after it, and a save writes the world into the scene's file, so an undo that restores the world restores the bytes.
    """

    SHEETS = {"res://sheet.png": (64, 32), "res://sheet_offset.png": (68, 36)}
    ART, PAIR = "res://art.tscn", "res://art_pair.tscn"

    def __init__(self, project, work, fault):
        self.workspace = work / "workspace"
        shutil.copytree(project, self.workspace)
        self.fault = fault
        self.closed = False
        self.stderr = []
        self.scenes = []
        self.histories = {}
        self.remembered = {"simplification": 2.0, "shrink": 0, "grow": 2}
        self.remembered_grid = {"offset": [0, 0], "separation": [0, 0]}
        self.world = self.fresh_world()
        self.initial = self.files()

    @staticmethod
    def fresh_world():
        return {
            "z": None, "siblings": 0, "converted": 0,
            "walker": "walk", "walker_frames": {"walk": [2, 5.0, True], "idle": [1, 5.0, True]},
            "A": "idle", "B": "walk", "shared": {"idle": [1, 5.0, True], "walk": [2, 5.0, True]},
        }

    def files(self):
        return {p.relative_to(self.workspace).as_posix(): p.read_bytes() for p in self.workspace.rglob("*") if p.is_file()}

    def local(self, path):
        return self.workspace / path.removeprefix("res://")

    def entry(self, path):
        for s in self.scenes:
            if s["path"] == path:
                return s
        entry = {"path": path, "unsaved": False, "current": True}
        self.scenes.append(entry)
        return entry

    def history(self, path):
        return self.histories.setdefault(path, {"actions": [], "steps": [], "position": -1})

    def serialized(self, path):
        text = self.initial[path.removeprefix("res://")].decode("utf-8")
        world = self.world
        lines = []
        if path == self.ART:
            if world["z"] is not None:
                lines.append("z_index = " + str(world["z"]))
            lines += ['type="CollisionPolygon2D"'] * world["siblings"] + ["; converted"] * world["converted"]
            lines.append("animation = &\"" + world["walker"] + "\"")
            frames = world["walker_frames"]
        else:
            lines.append("A = &\"" + world["A"] + "\"")
            lines.append("B = &\"" + world["B"] + "\"")
            frames = world["shared"]
        for name in sorted(frames):
            count, speed, loop = frames[name]
            lines.append('"name": ' + name + ', "frames": ' + str(count) + ', "speed": ' + str(float(speed)) + ', "loop": ' + str(loop))
        return (text + "\n" + "\n".join(lines) + "\n").encode("utf-8")

    def persist(self, path, save):
        if save:
            self.local(path).write_bytes(self.serialized(path))
            self.entry(path)["unsaved"] = self.fault == "still_unsaved"
        else:
            self.entry(path)["unsaved"] = True

    def commit(self, path, names, change, save=True, undone=None):
        """Apply `change(world)` as actions `names` of the scene's history (one entry holding the world around them)."""
        before = copy.deepcopy(self.world)
        change(self.world)
        after = copy.deepcopy(self.world)
        history = self.history(path)
        del history["actions"][history["position"] + 1:]
        del history["steps"][history["position"] + 1:]
        for name in names:
            history["actions"].append(name)
            history["steps"].append((before if undone is None else undone(before, after), after))
        history["position"] = len(history["actions"]) - 1
        self.persist(path, save)

    def grid(self, args):
        width, height = self.SHEETS[args["sheet"]]
        offset = args.get("offset", self.remembered_grid["offset"] if self.fault == "leaky_grid" else [0, 0])
        separation = args.get("separation", self.remembered_grid["separation"] if self.fault == "leaky_grid" else [0, 0])
        h, v = args["h"], args["v"]
        size = args.get("frame_size") or [(width - offset[0] - separation[0] * (h - 1)) // h, (height - offset[1] - separation[1] * (v - 1)) // v]
        if "offset" in args:
            self.remembered_grid = {"offset": offset, "separation": separation}
        cells = [[offset[0] + (i % h) * (size[0] + separation[0]), offset[1] + (i // h) * (size[1] + separation[1]), size[0], size[1]] for i in range(h * v)]
        return size, cells

    def ok(self, data=None):
        return {"result": {"structuredContent": data or {}}}

    def refused(self, code, reason):
        return {"result": {"isError": True, "structuredContent": {"details": {"code": code, "reason": reason}}}}

    def frames_of(self, scene, node):
        if scene == self.ART:
            return self.world["walker_frames"] if node == "Walker" else {}
        return self.world["shared"]

    def inactive(self, scene):
        return not self.entry(scene)["current"]

    def request(self, method, params, timeout=0):
        name, args = params["name"], params["arguments"]
        scene = args.get("scene")
        world = self.world
        if name == "host_info":
            return self.ok({"ready": True, "project": {"path": str(self.workspace)}})
        if name == "scene_open":
            known = any(s["path"] == args["path"] for s in self.scenes)
            for s in self.scenes:
                s["current"] = False
            self.entry(args["path"])["current"] = True
            if not known:
                self.history(args["path"])
        elif name == "scene_list_open":
            return self.ok({"scenes": [dict(s) for s in self.scenes]})
        elif name == "scene_close":
            self.scenes = [s for s in self.scenes if s["path"] != args["path"]]
            self.histories.pop(args["path"], None)
        elif name == "scene_save":
            self.persist(args["path"], True)
        elif name == "node_set_property":
            self.entry(scene)["unsaved"] = True
            world["z"] = args["value"]
        elif name == "sprite_art_preview":
            if self.inactive(scene) and self.fault == "inactive_crash":
                return self.refused("not_ready", "crash")
            if self.inactive(scene) and self.fault == "inactive_switch":
                for s in self.scenes:
                    s["current"] = s["path"] == scene
            if args["node"] == "HolderEditable/Inner":
                return self.refused("not_editable", "foreign")
            if args["node"] == "Empty":
                return self.refused("not_editable", "empty_texture")
            if self.fault == "leaky_defaults":
                params_in = {**self.remembered, **{k: args[k] for k in ("simplification", "shrink", "grow") if k in args}}
            else:
                params_in = {"simplification": args.get("simplification", 2.0), "shrink": args.get("shrink", 0), "grow": args.get("grow", 2)}
            self.remembered = params_in
            return self.ok({**params_in, "valid": True, "polygons": [[list(params_in.values())]], "vertex_count": 6})
        elif name == "sprite_art_create_sibling":
            if self.fault == "leaky_defaults":
                self.remembered = {**self.remembered, **{k: args[k] for k in ("simplification", "shrink", "grow") if k in args}}
            else:
                self.remembered = {"simplification": args.get("simplification", 2.0), "shrink": args.get("shrink", 0), "grow": args.get("grow", 2)}
            action = "Create CollisionPolygon2D Sibling" if args["kind"] == "collision_polygon" else "Create LightOccluder2D Sibling"
            islands = 2 if args["node"] == "Islands" else 1

            def create(w):
                w["siblings"] += islands
                if self.fault == "lost_edit":
                    w["z"] = None
            self.commit(scene, [action] * (islands if self.fault == "split_steps" else 1), create, args.get("save", True))
            return self.ok()
        elif name == "sprite_art_convert":
            def convert(w):
                w["converted"] += 1
            self.commit(scene, ["Convert to Polygon2D" if args["kind"] == "polygon_2d" else "Convert to MeshInstance2D"], convert, args.get("save", True))
            return self.ok()
        elif name == "sprite_frames_info":
            if args["node"] == "External":
                return self.ok({"animation": "walk", "animations": [], "in_scene": False, "read_only": False})
            if args["node"] == "InstancedFrames":
                owner_active = any(s["path"] == "res://animated_unit.tscn" and s["current"] for s in self.scenes)
                read_only = False if (owner_active and self.fault == "inactive_foreign_writable") else True
                return self.ok({"animation": "default", "animations": [], "in_scene": False, "read_only": read_only})
            frames = self.frames_of(scene, args["node"])
            current = world["walker"] if scene == self.ART else world[args["node"]]
            data = {"animation": current, "in_scene": True, "read_only": self.inactive(scene) and self.fault == "inactive_read_only",
                    "animations": [{"name": n, "frame_count": frames[n][0], "fps": frames[n][1], "loop": frames[n][2]} for n in sorted(frames)]}
            if "sheet" in args:
                size, cells = self.grid(args)
                data["sheet"] = {"regions": [{"cell": i, "region": region} for i, region in enumerate(cells)]}
            return self.ok(data)
        elif name == "sprite_frames_add_from_sheet":
            size, cells = self.grid(args)
            chosen = args.get("cells", list(range(len(cells))))
            other = args["animation"] != world["walker"]
            if other and self.fault == "animation_changed":
                world["walker"] = args["animation"]

            def append(w):
                w["walker_frames"][args["animation"]][0] += len(chosen)
            names = ["Add Frame"]
            if other and self.fault == "extra_change_animation":
                names = ["Change Animation", "Add Frame"]
            self.commit(scene, names, append, args.get("save", True))
            return self.ok({"frame_size": size, "added": [{"index": i, "cell": c, "region": cells[c]} for i, c in enumerate(chosen)]})
        elif name == "sprite_frames_animation_set":
            frames = lambda w: w["walker_frames"] if scene == self.ART else w["shared"]

            def change(w):
                if "fps" in args:
                    frames(w)[args["animation"]][1] = args["fps"]
                else:
                    frames(w)[args["animation"]][2] = args["loop"]
            self.commit(scene, ["Change Animation FPS" if "fps" in args else "Change Animation Loop"], change, args.get("save", True))
            return self.ok()
        elif name == "sprite_frames_animation_add":
            node = args["node"]

            def add(w):
                (w["walker_frames"] if scene == self.ART else w["shared"])[args["name"]] = [0, 5.0, True]
                w["walker" if scene == self.ART else node] = args["name"]

            def undone(before, after):
                undo = copy.deepcopy(before)
                if self.fault == "wrong_node" and scene == self.PAIR:
                    # The undo restores the other node's animation, not the node the add named.
                    undo["A"], undo["B"] = after["A"], before["A"]
                if self.fault == "node_kept":
                    undo["walker"], undo["A"] = after["walker"], after["A"]
                return undo
            self.commit(scene, ["Add Animation"], add, args.get("save", True), undone)
            return self.ok()
        elif name == "editor_history":
            history = self.history(scene)
            entry = next((s for s in self.scenes if s["path"] == scene), None)
            return self.ok({"actions": list(history["actions"]), "position": history["position"], "unsaved": bool(entry and entry["unsaved"])})
        elif name in ("editor_undo", "editor_redo"):
            history = self.history(scene)
            if name == "editor_undo":
                self.world = copy.deepcopy(history["steps"][history["position"]][0])
                history["position"] -= 1
            else:
                history["position"] += 1
                self.world = copy.deepcopy(history["steps"][history["position"]][1])
            self.persist(scene, args.get("save", False))
            if name == "editor_undo" and self.fault == "undo_mismatch":
                with self.local(scene).open("ab") as handle:
                    handle.write(b"; wrong\n")
        elif name == "transaction_revert":
            for path in list(self.files()):
                if path not in self.initial:
                    (self.workspace / path).unlink()
            for path, blob in self.initial.items():
                (self.workspace / path).write_bytes(blob)
            self.histories.clear()
            self.world = self.fresh_world()
            for s in self.scenes:
                s["unsaved"] = False
        return self.ok()

    def close(self):
        self.closed = True
        return 0


class ArtGuardSuiteTests(unittest.TestCase):
    def run_suite(self, fault=None):
        data = reference.load_cases()
        clients, starts = [], []
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)

            def start(cfg, project, data_root, session, **kwargs):
                client = ArtGuardClient(project, root, fault)
                clients.append(client)
                starts.append(kwargs)
                return client

            with patch.object(gates, "start_client", side_effect=start), patch.object(gates, "initialize"):
                problems = gates.differential_art_guards(SimpleNamespace(work=root), root / "gate", data)
        self.assertTrue(clients[0].closed)
        return problems, starts[0]

    def test_a_correct_pipeline_passes_every_section(self):
        problems, kwargs = self.run_suite()
        self.assertEqual(problems, [])
        # The suite needs no test tools: every call it makes is a shipped tool.
        self.assertNotIn("test_tools", kwargs)

    def test_each_failure_is_reported_under_its_section(self):
        for fault, expected in (("leaky_defaults", "no leak: the default preview changed"),
                                ("leaky_grid", "no leak: a sheet call after an offset grid"),
                                ("animation_changed", "no leak: naming another animation changed the node's animation"),
                                ("lost_edit", "unsaved edits: the sprite art call did not save the earlier edit"),
                                ("still_unsaved", "unsaved edits: the scene is still unsaved"),
                                ("undo_mismatch", "one undo did not restore every byte"),
                                ("split_steps", "undo step(s) recorded, expected 1"),
                                ("extra_change_animation", "frames into another animation: 2 undo step(s) recorded, expected 1"),
                                ("animation_changed", "frames into another animation: the node's animation changed"),
                                ("node_kept", "animation add: the node's animation at undo"),
                                ("wrong_node", "two nodes: the second undo left A on"),
                                ("inactive_crash", "inactive tab: sprite_art_preview call failed"),
                                ("inactive_switch", "inactive tab: a read switched the tab"),
                                ("inactive_read_only", "inactive tab: the frames of the scene are reported"),
                                ("inactive_foreign_writable", "inactive tab: instanced frames with owner scene active")):
            with self.subTest(fault=fault):
                problems, _ = self.run_suite(fault)
                self.assertTrue(any(expected in problem for problem in problems), (fault, problems))

    def test_gate_reports_art_guard_failures_and_passes_when_clean(self):
        for guards, passed in (([], True), (["exact undo: one undo did not restore every byte"], False)):
            with self.subTest(guards=guards):
                data = reference.load_cases()
                used = gates.rah_diff.ExpectedDifference("M2-OPS-D2", "*", "res://*", re.compile("^/actions$"))
                outcome = dict(id="case", operation="add", status="passed", problems=[],
                               matched_ids={"M2-OPS-D2"}, rule_counts={used: 1})
                with tempfile.TemporaryDirectory() as folder:
                    root = Path(folder)
                    (root / "stock").mkdir()
                    (root / "stock" / gates.CONSOLE_EXE).touch()
                    with patch.object(gates.rah_diff, "load_expected_differences", return_value=[used]), \
                            patch.object(gates, "differential_case", return_value=outcome), \
                            patch.object(gates, "differential_file_case", return_value=outcome), \
                            patch.object(gates, "differential_safety", return_value=[]), \
                            patch.object(gates, "differential_animation_guards", return_value=[]), \
                            patch.object(gates, "differential_art_guards", return_value=guards), \
                            patch.object(gates, "differential_tile_guards", return_value=[]), \
                            patch("builtins.print"), \
                            patch.object(gates, "record") as record:
                        gates.gate_differential(SimpleNamespace(work=root), root)
                self.assertIs(record.call_args.args[1], passed)
                self.assertIn("art guards " + ("ok" if passed else "1 problem(s)"), record.call_args.args[2])


class ArtCaseTests(unittest.TestCase):
    """The sprite art and sprite sheet cases (M6c step 5b): translation, guards and the reference's evidence."""

    # Refusals the stock editor itself makes (its error dialog), so the reference records no guard for them.
    NATURAL = {"art-sibling-empty-texture-refused", "art-sibling-foreign-refused", "art-sibling-clear-art-refused",
               "art-sibling-shrink-away-refused", "art-convert-clear-art-refused"}
    DECISIONS = {
        "M6C-D14": ("art-sibling-not-sprite-refused", "art-sibling-noneditable-refused", "art-sibling-placeholder-refused"),
        "M6C-D15": ("art-sibling-simplification-range-refused", "art-sibling-simplification-step-refused", "art-sibling-shrink-range-refused"),
        "M6C-D17": ("art-convert-instance-refused", "art-convert-inherited-refused"),
        "M6C-D19": ("art-frames-external-refused", "art-frames-no-frames-refused", "art-frames-instanced-refused", "art-frames-missing-animation-refused"),
        "M6C-D20": ("art-frames-missing-sheet-refused", "art-frames-sheet-not-texture-refused", "art-frames-grid-out-of-bounds-refused",
                    "art-frames-cell-out-of-range-refused", "art-frames-duplicate-cell-refused", "art-frames-no-cells-refused"),
        "M6C-D21": ("art-frames-bad-name-refused", "art-frames-animation-exists-refused", "art-frames-fps-range-refused",
                    "art-frames-fps-step-refused", "art-frames-fps-no-change-refused"),
    }

    def cases(self):
        data = reference.load_cases()
        return data, [c for c in data["cases"] if c["operation"] in reference.ART_OPERATIONS]

    def test_every_art_operation_has_successes_and_refusals_on_its_own_fixture(self):
        data, cases = self.cases()
        self.assertEqual(len(cases), 61)
        self.assertEqual({c["operation"] for c in cases}, set(reference.ART_OPERATIONS))
        for operation in reference.ART_OPERATIONS:
            group = [c for c in cases if c["operation"] == operation]
            self.assertTrue([c for c in group if c["expected"] == "ok"], operation)
            self.assertTrue([c for c in group if c["expected"] != "ok"], operation)
        for case in cases:
            self.assertTrue(case["id"].startswith("art-"))
            self.assertEqual(case["fixture"], "tests/fixtures/art2d")
            self.assertEqual(gates.differential_tool(case), case["operation"])
            self.assertIs(case["arguments"]["save"], True)
            self.assertEqual(case["undo_redo"], case["expected"] == "ok" and case["id"] != "art-frames-add-other-animation", case["id"])
            if case["expected"] != "ok":
                self.assertIn("expected_reason", case)
        self.assertEqual(reference.fixture_root(data, cases[0]), gates.REPO / "tests/fixtures/art2d")

    def test_cases_translate_into_the_editors_own_steps(self):
        data, cases = self.cases()
        for case in cases:
            args = case["arguments"]
            steps = reference.reference_steps(data, case)["steps"]
            names = [s["op"] for s in steps]
            self.assertEqual(names[:3], ["settings", "open", "select"], case["id"])
            self.assertEqual(steps[2]["nodes"], [args["node"]], case["id"])
            if case["operation"] in ("sprite_art_create_sibling", "sprite_art_convert"):
                self.assertEqual(names[3:5], ["sprite_art_open", "sprite_art_confirm"], case["id"])
                # The dialog's own defaults are typed in explicitly, so a case never inherits a remembered value.
                self.assertEqual((steps[3]["simplification"], steps[3]["shrink"], steps[3]["grow"]),
                                 (args.get("simplification", 2), args.get("shrink", 0), args.get("grow", 2)), case["id"])
            elif case["operation"] == "sprite_frames_add_from_sheet":
                self.assertEqual(names[3:5], ["sprite_frames_pick", "sprite_frames_add"], case["id"])
                self.assertEqual(steps[4]["order"], args.get("order", "selection"), case["id"])
                self.assertEqual(steps[3]["animation"], args["animation"], case["id"])
            elif case["operation"] == "sprite_frames_animation_add":
                self.assertEqual(names[3:5], ["sprite_frames_animation_add", "sprite_frames_animation_rename"], case["id"])
            else:
                self.assertEqual(names[3:5], ["sprite_frames_pick", "sprite_frames_animation_set"], case["id"])
                self.assertEqual({k for k in steps[4] if k in ("fps", "loop")}, {k for k in args if k in ("fps", "loop")}, case["id"])
            # Every step the status of the case is read from is named as such.
            for step in steps[3:5]:
                self.assertIn(step["op"], reference.SCENE_OP_STEPS)

    def test_guards_match_reasons_and_each_decision_covers_its_cases(self):
        data, cases = self.cases()
        index = json.loads((gates.DIFFERENTIAL_ROOT / "golden/index.json").read_text())
        rules = rah_diff.load_expected_differences(known_ids=gates.DIFFERENTIAL_DECISIONS)
        owner_of = {cid: decision for decision, ids in self.DECISIONS.items() for cid in ids}
        for case in cases:
            golden = gates.differential_golden(gates.DIFFERENTIAL_ROOT / "golden", case, index, data)
            guards = [s["guard"] for s in golden["driver"]["steps"] if s.get("status") == "refused" and "guard" in s]
            refused = [s for s in golden["driver"]["steps"] if s.get("status") == "refused"]
            if case["expected"] == "ok":
                self.assertEqual(refused, [], case["id"])
                continue
            self.assertEqual(len(refused), 1, case["id"])
            if case["id"] in self.NATURAL:
                self.assertEqual(guards, [], case["id"])
                self.assertNotIn(case["id"], owner_of)
                continue
            self.assertEqual(guards, [case["expected_reason"] or case["expected"]], case["id"])
            owners = {r.id for r in rules if r.matches(case["id"], case["scene"], "/guard")}
            self.assertEqual(owners, {owner_of[case["id"]]}, case["id"])

    def test_the_stock_editor_reproduces_e35_and_e36(self):
        data, cases = self.cases()
        by_id = {c["id"]: c for c in cases}
        rules = rah_diff.load_expected_differences(known_ids=gates.DIFFERENTIAL_DECISIONS)
        # E35: one stock undo step per polygon, so two islands are two steps and the case declares both.
        for cid, name in (("art-sibling-collision-islands", "Create CollisionPolygon2D Sibling"),
                          ("art-sibling-occluder-islands", "Create LightOccluder2D Sibling")):
            self.assertEqual(by_id[cid]["reference_undo_steps"], 2)
            golden = json.loads((gates.DIFFERENTIAL_ROOT / "golden" / cid / "result.json").read_text())
            save = next(s for s in golden["driver"]["steps"] if s["op"] == "save" and s.get("label") == "op")
            self.assertEqual(save["history"]["actions"], [name, name])
            self.assertTrue([r for r in rules if r.matches(cid, "res://art.tscn", "/actions/1")])
        for cid in ("art-sibling-collision-centered", "art-sibling-collision-root", "art-convert-polygon-islands"):
            golden = json.loads((gates.DIFFERENTIAL_ROOT / "golden" / cid / "result.json").read_text())
            save = next(s for s in golden["driver"]["steps"] if s["op"] == "save" and s.get("label") == "op")
            self.assertEqual(len(save["history"]["actions"]), 1, cid)
        # E36: the stock Convert permits what Change Type refuses; the reference ran it and undid it.
        for cid in ("art-convert-instance-refused", "art-convert-inherited-refused"):
            golden = json.loads((gates.DIFFERENTIAL_ROOT / "golden" / cid / "result.json").read_text())
            confirm = next(s for s in golden["driver"]["steps"] if s["op"] == "sprite_art_confirm")
            self.assertEqual(confirm["stock_convert"], "permits")
            self.assertTrue([r for r in rules if r.matches(cid, by_id[cid]["scene"], "/stock_convert")])

    def test_history_decisions_cover_exactly_the_reference_only_actions(self):
        """D18, D21 and D22 excuse the reference's extra undo steps and nothing else: the second action and the position
        (D18, D21), the first two actions and the position (D22), and for D22 the one node's animation and its text."""
        rules = rah_diff.load_expected_differences(known_ids=gates.DIFFERENTIAL_DECISIONS)

        def covered(case, pointer, decision, scene="res://art.tscn", channel="file"):
            return {r.id for r in rules if r.matches(case, scene, pointer, channel=channel)} == {decision}

        def uncovered(case, pointer, scene="res://art.tscn"):
            return not [r for r in rules if r.matches(case, scene, pointer)]

        def saved(case, label="op"):
            golden = json.loads((gates.DIFFERENTIAL_ROOT / "golden" / case / "result.json").read_text())
            return next(s for s in golden["driver"]["steps"] if s["op"] == "save" and s.get("label") == label)["history"]

        for case, name in (("art-sibling-collision-islands", "Create CollisionPolygon2D Sibling"),
                           ("art-sibling-occluder-islands", "Create LightOccluder2D Sibling")):
            self.assertEqual(saved(case)["actions"], [name, name])
            for pointer in ("/actions/1", "/position"):
                self.assertTrue(covered(case, pointer, "M6C-D18"), (case, pointer))
            for pointer in ("/actions", "/actions/0", "/actions/2", "/unsaved", "/guard"):
                self.assertTrue(uncovered(case, pointer), (case, pointer))
        case = "art-frames-animation-add"
        self.assertEqual(saved(case)["actions"], ["Add Animation", "Rename Animation"])
        for pointer in ("/actions/1", "/position"):
            self.assertTrue(covered(case, pointer, "M6C-D21"), pointer)
        for pointer in ("/actions", "/actions/0", "/actions/2", "/unsaved", "/nodes/16/properties/animation"):
            self.assertTrue(uncovered(case, pointer), pointer)
        case = "art-frames-add-other-animation"
        self.assertEqual(saved(case)["actions"], ["Change Animation", "Add Frame"])
        for pointer in ("/actions/0", "/actions/1", "/position", "/nodes/16/properties/animation"):
            self.assertTrue(covered(case, pointer, "M6C-D22"), pointer)
        for pointer in ("/actions", "/actions/2", "/unsaved", "/nodes/3/properties/animation", "/nodes/160/properties/animation",
                        "/nodes/16/properties/sprite_frames", "/nodes/17/properties/animation"):
            self.assertTrue(uncovered(case, pointer), pointer)
        # The node the animation rule names is the one the case adds to, and only its animation line is excused.
        data, cases = self.cases()
        target = next(c for c in cases if c["id"] == case)["arguments"]["node"]
        dump = json.loads((gates.DIFFERENTIAL_ROOT / "golden" / case / "op" / "dump.json").read_text())
        self.assertEqual(dump["files"]["res://art.tscn"]["nodes"][16]["name"], target)
        for line in ('-animation = &"idle"', '+animation = &"walk"'):
            self.assertTrue(covered(case, line, "M6C-D22"), line)
        for line in ('+animation = &"idle"', '-animation = &"walk"', '-animation = &"run"', '-animation = &"idle" '):
            self.assertTrue(uncovered(case, line), line)

    def test_d22_selection_check_requires_unchanged_baseline_and_target_golden(self):
        """M6C-D22 excuses only an unchanged RAH selection when the golden selects exactly the requested node."""
        data, cases = self.cases()
        by_id = {c["id"]: c for c in cases}
        rules = rah_diff.load_expected_differences(known_ids=gates.DIFFERENTIAL_DECISIONS)

        def golden_with(sel):
            return {"driver": {"steps": [{"op": "save", "label": "op", "selection": sel}]}}

        # Every successful SpriteFrames case passes when RAH keeps the initial selection and the golden selects the node.
        for case in [c for c in cases if c["operation"] in gates.SPRITE_FRAMES_WRITE_OPERATIONS and c["expected"] == "ok"]:
            target = case["arguments"]["node"]
            res = gates.differential_selection(case, "op", golden_with([target]), {"selection": []}, rules, initial_selection=[])
            self.assertTrue(res.ok, case["id"])
            self.assertEqual(res.matched_ids, {"M6C-D22"}, case["id"])

        sample = by_id["art-frames-add-all-cells"]
        # Accidental selection of the target node fails even though it matches the golden.
        res = gates.differential_selection(sample, "op", golden_with(["Walker"]), {"selection": ["Walker"]}, rules, initial_selection=[])
        self.assertFalse(res.ok)
        # Wrong singleton fails whether the golden selected the target or nothing.
        for ref_sel in (["Walker"], []):
            res = gates.differential_selection(sample, "op", golden_with(ref_sel), {"selection": ["Unrelated"]}, rules, initial_selection=[])
            self.assertFalse(res.ok, ref_sel)
        # Clearing a non-empty initial selection fails.
        res = gates.differential_selection(sample, "op", golden_with(["Walker"]), {"selection": []}, rules, initial_selection=["Other"])
        self.assertFalse(res.ok)
        # Golden selecting a different node than the target is not excused by D22.
        res = gates.differential_selection(sample, "op", golden_with(["Other"]), {"selection": []}, rules, initial_selection=[])
        self.assertFalse(res.ok)
        # Missing initial_selection fails closed.
        with self.assertRaisesRegex(RuntimeError, "initial editor selection unavailable"):
            gates.differential_selection(sample, "op", golden_with(["Walker"]), {"selection": []}, rules)
        # Non-SpriteFrames art cases cannot use D22 to skip selection equality.
        sibling = by_id["art-sibling-collision-centered"]
        res = gates.differential_selection(sibling, "op", golden_with(["Centered"]), {"selection": []}, rules, initial_selection=[])
        self.assertFalse(res.ok)
        # No raw /selection/0 rule exists for D22 anymore.
        self.assertFalse([r for r in rules if r.id == "M6C-D22" and r.matches(sample["id"], sample["scene"], "/selection/0")])

    def test_differential_case_rejects_d22_selection_regressions_across_op_undo_redo(self):
        harness = DifferentialGateTests()
        result, _, _ = harness.run_case(cid="art-frames-animation-set-loop")
        self.assertEqual(result["status"], "passed", result["problems"])
        self.assertEqual(result["matched_ids"], {"M6C-D22"})
        for fault in ("selection_target", "selection_wrong"):
            with self.subTest(fault=fault):
                result, _, _ = harness.run_case(fault=fault, cid="art-frames-animation-set-loop")
                self.assertEqual(result["status"], "failed")
                self.assertEqual([p.split(":")[0] for p in result["problems"] if "editor selection differs" in p],
                                 ["op", "undo", "redo"], result["problems"])

    def test_the_fixture_has_every_scene_and_image_the_cases_name(self):
        data, cases = self.cases()
        root = gates.REPO / "tests/fixtures/art2d"
        for case in cases:
            self.assertTrue((root / case["scene"].removeprefix("res://")).is_file(), case["id"])
            sheet = case["arguments"].get("sheet", "")
            if sheet and "no_such" not in sheet:
                self.assertTrue((root / sheet.removeprefix("res://")).is_file(), case["id"])
        for image in root.glob("*.png"):
            self.assertTrue(image.with_name(image.name + ".import").is_file(), image.name)
            self.assertIn("compress/mode=0", image.with_name(image.name + ".import").read_text())
        self.assertTrue((root / "addons/rah_ct/plugin.gd.uid").is_file())


class TileCaseTests(unittest.TestCase):
    """The TileSet and TileMapLayer cases (M6c step 5c): translation, histories, guards and the fixture."""

    # Refusals the stock editor makes itself (no action recorded), so the reference records no guard for them.
    NATURAL = {"tiles-bucket-nothing-painted-refused"}
    DECISIONS = {
        "M6C-D24": ("tiles-half-offset-rotate-refused",),
        "M6C-D29": ("tiles-deprecated-tile-map-refused", "tiles-terrain-deprecated-refused", "tiles-hidden-layer-refused",
                    "tiles-terrain-hidden-refused", "tiles-disabled-layer-refused", "tiles-no-tile-set-refused",
                    "tiles-non-editable-instance-refused"),
    }

    def cases(self):
        data = reference.load_cases()
        return data, [c for c in data["cases"] if c["operation"] in reference.TILE_OPERATIONS]

    def test_every_tile_operation_has_successes_and_the_cases_use_their_own_fixture(self):
        data, cases = self.cases()
        self.assertEqual(len(cases), 76)
        self.assertEqual({c["operation"] for c in cases}, set(reference.TILE_OPERATIONS))
        for operation in reference.TILE_OPERATIONS:
            self.assertTrue([c for c in cases if c["operation"] == operation and c["expected"] == "ok"], operation)
        for case in cases:
            self.assertTrue(case["id"].startswith("tiles-"))
            self.assertEqual(case["fixture"], "tests/fixtures/tiles")
            self.assertEqual(gates.differential_tool(case), case["operation"])
            self.assertIs(case["arguments"]["save"], True)
            self.assertEqual(case["undo_redo"], case["expected"] == "ok", case["id"])
            if case["expected"] != "ok":
                self.assertIn("expected_reason", case)
        self.assertEqual(reference.fixture_root(data, cases[0]), gates.REPO / "tests/fixtures/tiles")
        self.assertEqual(len({c["id"] for c in cases}), len(cases))

    def test_histories_follow_the_file_the_scene_and_the_inspector(self):
        data, cases = self.cases()
        by_id = {c["id"]: c for c in cases}
        self.assertEqual(reference.tile_history(by_id["tiles-atlas-add-file"]), "global")
        self.assertEqual(reference.tile_history(by_id["tiles-atlas-add-built-in"]), "scene")
        self.assertEqual(reference.tile_history(by_id["tiles-atlas-prop-built-in"]), "global")  # The inspector's proxy object.
        # RAH records the field edit of a built-in TileSet in the scene's history like every other atlas command (M6C-D30).
        self.assertEqual(reference.tile_history_rah(by_id["tiles-atlas-prop-built-in"]), "scene")
        self.assertEqual(reference.tile_history_rah(by_id["tiles-atlas-prop-margins"]), "global")
        for case in cases:
            if case["id"] != "tiles-atlas-prop-built-in":
                self.assertEqual(reference.tile_history_rah(case), reference.tile_history(case), case["id"])
        self.assertEqual(reference.tile_history(by_id["tiles-paint-single"]), "scene")
        for case in cases:
            plan = reference.reference_steps(data, case)
            history = reference.tile_history(case)
            self.assertEqual(plan["resource_history"], history == "global", case["id"])
            file_edit = case["operation"] in reference.TILE_SET_OPERATIONS and case["arguments"]["path"].endswith(".tres")
            self.assertEqual(plan["save_scene"], not file_edit, case["id"])
            self.assertEqual(plan.get("global_history_stays_unsaved", False), history == "global" and not file_edit, case["id"])

    def test_cases_translate_into_the_editors_own_steps(self):
        data, cases = self.cases()
        for case in cases:
            args = case["arguments"]
            steps = reference.reference_steps(data, case)["steps"]
            names = [s["op"] for s in steps]
            self.assertEqual(names[:2], ["settings", "open"], case["id"])
            if case["operation"] in reference.TILE_SET_OPERATIONS:
                self.assertEqual(names[2], "tileset_open", case["id"])
                self.assertEqual(steps[2]["path"], args["path"])
                self.assertEqual(names[names.index("save") - 1], case["operation"], case["id"])  # The command, then the save.
                if "source" in args:
                    self.assertIn("tileset_source_pick", names, case["id"])
            else:
                self.assertEqual(names[2:4], ["select", "tilemap_open"], case["id"])
                self.assertEqual(steps[2]["nodes"], [args["node"]], case["id"])
                self.assertIn("tilemap_stroke", names, case["id"])
                stroke = next(s for s in steps if s["op"] == "tilemap_stroke")
                self.assertEqual(stroke["points"], args["points"], case["id"])
                self.assertEqual(stroke["tool"], args["tool"], case["id"])
                tab = next(s for s in steps if s["op"] == "tilemap_open")["tab"]
                self.assertEqual(tab, "terrains" if case["operation"] == "tilemap_paint_terrain" else ("patterns" if "pattern" in args else "tiles"), case["id"])
            if case["undo_redo"]:
                self.assertEqual(names[-5:], ["save", "undo", "save", "redo", "save"], case["id"])

    def test_guards_match_reasons_and_each_decision_covers_its_cases(self):
        data, cases = self.cases()
        by_id = {c["id"]: c for c in cases}
        refusals = {c["id"] for c in cases if c["expected"] != "ok"}
        decided = {cid for ids in self.DECISIONS.values() for cid in ids}
        self.assertEqual(refusals, decided | self.NATURAL)
        rules = rah_diff.load_expected_differences(known_ids=gates.DIFFERENTIAL_DECISIONS)
        for decision, ids in self.DECISIONS.items():
            for cid in ids:
                case = by_id[cid]
                self.assertTrue([r for r in rules if r.id == decision and r.matches(cid, case["scene"], "/guard")], cid)
        for cid in self.NATURAL:
            self.assertFalse([r for r in rules if r.matches(cid, by_id[cid]["scene"], "/guard")], cid)
        for decision in ("M6C-D23", "M6C-D24", "M6C-D25", "M6C-D26", "M6C-D27", "M6C-D28", "M6C-D29", "M6C-D30", "M6C-D31", "M6C-D32", "M6C-D33", "M6C-D34", "M6C-D35", "M6C-D36"):
            self.assertIn(decision, gates.DIFFERENTIAL_DECISIONS)

    def test_the_fixture_has_every_scene_and_image_the_cases_name(self):
        data, cases = self.cases()
        root = gates.REPO / "tests/fixtures/tiles"
        for case in cases:
            self.assertTrue((root / case["scene"].removeprefix("res://")).is_file(), case["id"])
            for key in ("path", "texture"):
                value = case["arguments"].get(key, "")
                if value:
                    self.assertTrue((root / value.removeprefix("res://")).is_file(), case["id"])
        for image in root.glob("*.png"):
            self.assertTrue(image.with_name(image.name + ".import").is_file(), image.name)
            self.assertIn("compress/mode=0", image.with_name(image.name + ".import").read_text())
        self.assertTrue((root / "addons/rah_ct/plugin.gd.uid").is_file())
        scene = (root / "tiles.tscn").read_text()
        for node in ("Ground", "Empty", "Built", "Terrain", "Sparse", "Hidden", "Disabled", "NoSet", "Half", "Legacy", "Holder", "HolderEditable"):
            self.assertIn('[node name="' + node + '"', scene)
        self.assertIn('[sub_resource type="TileSet" id="TileSet_7osof"]', scene)

    def test_goldens_exist_and_record_the_viewport_mouse_and_the_history(self):
        data, cases = self.cases()
        index = json.loads((gates.DIFFERENTIAL_ROOT / "golden/index.json").read_text())
        for case in cases:
            golden = gates.differential_golden(gates.DIFFERENTIAL_ROOT / "golden", case, index, data)
            strokes = [s for s in golden["driver"]["steps"] if s["op"] == "tilemap_stroke"]
            self.assertIsInstance(golden["driver"].get("stock_exit_bypassed"), bool, case["id"])
            for step in strokes:
                if step["status"] == "skipped":
                    continue  # A refused case runs no stroke.
                self.assertIn("mouse_error", step, case["id"])
                self.assertEqual(step["mouse_error"], 0, case["id"])
            if case["expected"] == "ok":
                saves = [s for s in golden["driver"]["steps"] if s["op"] == "save"]
                self.assertEqual(len(saves), 3 if case["undo_redo"] else 1, case["id"])

    def test_global_history_cases_compare_the_global_block(self):
        data, cases = self.cases()
        case = next(c for c in cases if c["id"] == "tiles-atlas-prop-margins")
        index = json.loads((gates.DIFFERENTIAL_ROOT / "golden/index.json").read_text())
        golden = gates.differential_golden(gates.DIFFERENTIAL_ROOT / "golden", case, index, data)
        history = next(s for s in golden["driver"]["steps"] if s["op"] == "save" and s["label"] == "op")["history"]
        rules = gates.rah_diff.load_expected_differences(known_ids=gates.DIFFERENTIAL_DECISIONS)
        state = {"actions": [], "position": -1, "unsaved": False, "global": dict(history, unsaved=False)}
        self.assertFalse(gates.differential_history(case, "op", golden, state, []).ok)
        self.assertTrue(gates.differential_history(case, "op", golden, state, rules).ok)
        wrong = {"actions": history["actions"], "position": history["position"], "unsaved": history["unsaved"], "global": {"actions": [], "position": -1, "unsaved": False}}
        self.assertFalse(gates.differential_history(case, "op", golden, wrong, rules).ok)
        scene_case = next(c for c in cases if c["id"] == "tiles-paint-single")
        scene_golden = gates.differential_golden(gates.DIFFERENTIAL_ROOT / "golden", scene_case, index, data)
        scene_history = next(s for s in scene_golden["driver"]["steps"] if s["op"] == "save" and s["label"] == "op")["history"]
        self.assertTrue(gates.differential_history(scene_case, "op", scene_golden, {**scene_history, "global": {}}, []).ok)


class TileGuardClient:
    """A stand-in sandbox for the tile guard suite: what a correct pipeline does, with one fault at a time.

    The live scenes and the TileSet are one `world`; every command is an action of its history (a scene's, or the global
    one) that holds the world before and after it, and a save writes the world into the file, so an undo that restores
    the world restores the bytes. Strokes, limits, busy refusals, the random sequence, visibility, erased cells, the
    stranded-tile refusal and the editor's exit report follow the tools' contracts; a fault breaks exactly one of them.
    """

    MAIN, SECOND, LAYERS, HOOKS = "res://tiles.tscn", "res://tiles_second.tscn", "res://tiles_layers.tscn", "res://tile_hooks.tscn"
    GROUND = "res://ground.tres"
    HIDDEN = ("Overlay/Under", "HiddenParent/Inner", "Hidden")
    TILE = (0, (0, 0), 0)

    def __init__(self, project, root, fault=None):
        self.workspace = root / "workspace"
        shutil.copytree(project, self.workspace)
        self.fault = fault
        self.closed = False
        self.stderr = []
        self.scenes = []
        self.histories = {}
        self.drag = None
        self.selection = []
        self.edited = None
        self.world = self.fresh_world()
        self.initial = self.files()

    @classmethod
    def fresh_world(cls):
        tile = cls.TILE
        return {
            "layers": {
                cls.MAIN: {"Ground": {(i, 0): tile for i in range(6)}, "Empty": {}, "Built": {(2, 2): tile}, "Terrain": {(0, 0): tile, (1, 0): tile},
                           "Sparse": {(0, 0): tile, (-30000, 20000): tile}, "Hidden": {}, "Disabled": {}, "Half": {}, "HolderEditable/Inner": {}},
                cls.SECOND: {"Layer": {}},
                cls.LAYERS: {"Overlay/Under": {(0, 0): tile}, "HiddenParent/Inner": {(0, 0): tile}, "Shown": {(0, 0): tile}},
                cls.HOOKS: {"Hooked": {(0, 0): tile, (1, 0): tile}, "Plain": {(0, 0): tile}},
            },
            "sources": {0: {"name": "", "tiles": [(0, 0), (1, 0), (2, 0), (3, 1)], "margins": [0, 0], "region": [16, 16], "texture": [64, 32], "next": None, "unsaved": False},
                        1: {"name": "", "tiles": [(x, y) for y in range(2) for x in range(4)], "margins": [0, 0], "region": [16, 16], "texture": [64, 32], "next": None, "unsaved": False},
                        3: {"name": "", "tiles": [(0, 0), (1, 0)], "margins": [2, 2], "region": [16, 16], "texture": [36, 20], "next": None, "unsaved": False}},
            "built_name": "", "stream": 0, "hooks": 1, "next_source": 4,
        }

    # --- Files and histories ---

    def files(self):
        return {p.relative_to(self.workspace).as_posix(): p.read_bytes() for p in self.workspace.rglob("*") if p.is_file()}

    def local(self, path):
        return self.workspace / path.removeprefix("res://")

    def serialized(self, path):
        text = self.initial[path.removeprefix("res://")].decode("utf-8")
        world, lines = self.world, []
        if path == self.GROUND:
            for sid in sorted(world["sources"]):
                source = world["sources"][sid]
                lines += ["source " + str(sid) + " name=" + source["name"] + " margins=" + str(source["margins"]) + " region=" + str(source["region"])]
                lines += sorted((str(x) + ":" + str(y) + "/0 = 0") if sid == 0 else ("s" + str(sid) + ":" + str(x) + ":" + str(y) + "/0 = 0") for x, y in source["tiles"])
                if source["next"] is not None:
                    lines.append(str(source["tiles"][0][0]) + ":" + str(source["tiles"][0][1]) + "/next_alternative_id = " + str(source["next"]))
        elif path in world["layers"]:
            for node, cells in sorted(world["layers"][path].items()):
                if cells:
                    lines.append(node + " " + json.dumps(sorted(cells)))
            if path == self.MAIN:
                lines.append("built_name = " + world["built_name"])
        return (text + "\n" + "\n".join(lines) + "\n").encode("utf-8")

    def entry(self, path):
        for s in self.scenes:
            if s["path"] == path:
                return s
        entry = {"path": path, "unsaved": False, "current": True}
        self.scenes.append(entry)
        return entry

    def history(self, key):
        return self.histories.setdefault(key, {"actions": [], "steps": [], "position": -1})

    def persist(self, path, save, scene=None):
        if save:
            self.local(path).write_bytes(self.serialized(path))
            if path == self.GROUND:
                for source in self.world["sources"].values():
                    source["unsaved"] = False
            else:
                self.entry(path)["unsaved"] = False
        elif path != self.GROUND:
            self.entry(path)["unsaved"] = True

    def slice_of(self, key):
        """What a history owns: the global one the TileSet's sources, a scene's its layers (and a built-in TileSet's name)."""
        if key == "global":
            return {"sources": copy.deepcopy(self.world["sources"]), "next_source": self.world["next_source"]}
        part = {"layer": copy.deepcopy(self.world["layers"][key])}
        if key == self.MAIN:
            part["built_name"] = self.world["built_name"]
        return part

    def apply_slice(self, key, part):
        if key == "global":
            self.world["sources"] = copy.deepcopy(part["sources"])
            self.world["next_source"] = part["next_source"]
            return
        self.world["layers"][key] = copy.deepcopy(part["layer"])
        if "built_name" in part:
            self.world["built_name"] = part["built_name"]

    def commit(self, key, name, change, save, path, undone=None):
        before = self.slice_of(key)
        change(self.world)
        after = self.slice_of(key)
        history = self.history(key)
        del history["actions"][history["position"] + 1:]
        del history["steps"][history["position"] + 1:]
        history["actions"].append(name)
        history["steps"].append((before if undone is None else undone(before, after), after))
        history["position"] = len(history["actions"]) - 1
        self.persist(path, save)

    # --- Replies ---

    def ok(self, data=None):
        return {"result": {"structuredContent": data or {}}}

    def refused(self, code, reason):
        return {"result": {"isError": True, "structuredContent": {"details": {"code": code, "reason": reason}}}}

    def listing(self, key):
        history = self.history(key)
        return {"actions": list(history["actions"]), "position": history["position"]}

    # --- Strokes ---

    def brush_cells(self, args):
        """The cells of the brush the call sets (relative to the point): a palette selection is its bounding box."""
        if "pattern" in args:
            return [(x, y) for x in range(2) for y in range(2 if args["pattern"] == 1 else 1)]
        tiles = args.get("tiles") or []
        if args.get("random") or not tiles:
            return [(0, 0)]
        xs = [t["atlas_coords"][0] for t in tiles]
        return [(x - min(xs), 0) for x in xs]

    def stroke(self, name, args):
        terrain = name == "tilemap_paint_terrain"
        scene, node, tool = args["scene"], args["node"], args["tool"]
        if self.drag is not None and self.fault != "busy_commits":
            return self.refused("busy", "drag")
        points = [tuple(p) for p in args["points"]]
        if any(abs(v) > 32767 and not (v == -32768) for p in points for v in p) or any(not -32768 <= v <= 32767 for p in points for v in p):
            return self.refused("bad_argument", "cell_out_of_range")
        if args.get("erase") and args.get("random"):
            return self.refused("bad_argument", "erase_random")
        if node == "Half" and "rotate_left" in args.get("transform", []):
            return self.refused("bad_argument", "transform_unavailable")
        flagged = [t.get("alternative", 0) for t in args.get("tiles", [])] + ([args["tile"].get("alternative", 0)] if "tile" in args else [])
        if any(a & 0x7000 for a in flagged) and not (self.fault == "alt_flags_terrain" and terrain) and not (self.fault == "alt_flags_paint" and not terrain):
            return self.refused("bad_argument", "transformed_alternative")
        if node in self.HIDDEN:
            self.scenes_current(scene)
            return self.refused("not_editable", "layer_hidden")
        brush = [(0, 0)] if terrain else self.brush_cells(args)
        limit = 4096 if terrain else 65536
        if tool == "rect":
            (ax, ay), (bx, by) = points
            area = (abs(bx - ax) + 1) * (abs(by - ay) + 1)
            cells = [(x, y) for x in range(min(ax, bx), max(ax, bx) + 1) for y in range(min(ay, by), max(ay, by) + 1)] if area <= limit else []
        elif tool == "line":
            (ax, ay), (bx, by) = points
            area = (max(abs(bx - ax), abs(by - ay)) + 1) * len(brush)
            cells = [(ax + round((bx - ax) * i / max(1, abs(bx - ax))), ay + round((by - ay) * i / max(1, abs(bx - ax)))) for i in range(abs(bx - ax) + 1)] if area <= limit else []
        elif tool == "bucket":
            area = limit + 1 if node == "Sparse" else 1
            cells = list(points)
        else:
            area = len(points) * 8
            cells = []
            for i, point in enumerate(points):
                if i:
                    last = points[i - 1]
                    steps = max(abs(point[0] - last[0]), abs(point[1] - last[1]), 1)
                    cells += [(last[0] + round((point[0] - last[0]) * s / steps), last[1] + round((point[1] - last[1]) * s / steps)) for s in range(1, steps + 1)]
                else:
                    cells.append(point)
            area = len(cells) * len(brush)
        if area > limit:
            return self.refused("bad_argument", "too_many_cells")
        stamped = {(cx + dx, cy + dy) for cx, cy in cells for dx, dy in brush}
        wrapped = {(((x + 32768) % 65536) - 32768, ((y + 32768) % 65536) - 32768) for x, y in stamped}
        if any(not (-32768 <= v <= 32767) for cell in stamped for v in cell):
            if self.fault != "wrap":
                if self.fault == "limits_dirty":
                    self.world["layers"][scene][node][(0, 0)] = self.TILE
                if self.fault == "staged_dirty" and scene == self.HOOKS:
                    self.world["hooks"] += 1  # The batches before the refused one were written to the layer and put back.
                if self.fault == "staged_values" and scene == self.HOOKS:
                    self.world["layers"][scene][node][(0, 0)] = (0, (1, 0), 0)  # Put back with another value.
                return self.refused("bad_argument", "cell_out_of_range")
            stamped = wrapped
        self.scenes_current(scene)
        self.select(node, scene)
        seed = args.get("seed")
        erase = bool(args.get("erase"))
        before = {cell: self.world["layers"][scene][node].get(cell) for cell in stamped}
        picks = {}

        def pick(cell):
            if not args.get("random") and not terrain:
                return (args["tiles"][0]["source"], tuple(args["tiles"][0]["atlas_coords"]), args["tiles"][0].get("alternative", 0)) if "tiles" in args else (0, (0, 0), 0)
            if seed is not None:
                if self.fault == "global_stream":
                    self.world["stream"] = seed
                return (0, ((hash((seed, cell)) % 3), 0), 0) if not terrain else (1, (2 + hash((seed, cell)) % 2, 1), 0)
            self.world["stream"] = (self.world["stream"] * 1103515245 + 12345) % 2147483648
            return (0, (self.world["stream"] % 3, 0), 0)

        def change(w):
            layer = w["layers"][scene][node]
            for cell in sorted(stamped):
                if erase:
                    layer.pop(cell, None)
                else:
                    layer[cell] = picks.setdefault(cell, pick(cell))
        self.commit(scene, "Paint terrain" if terrain else "Paint tiles", change, args.get("save", True), scene)
        if self.fault == "hooks_update" and scene == self.HOOKS and erase:
            self.world["hooks"] += 1
        if scene == self.HOOKS and node == "Hooked":
            self.world["hooks"] += 1  # The layer that changed runs its script's update.
        after = self.world["layers"][scene][node]
        changed = [cell for cell in sorted(stamped, key=lambda c: (c[1], c[0])) if before[cell] != after.get(cell)]
        shown = [{"cell": list(c), "before": None if before[c] is None else {"source": before[c][0], "atlas_coords": list(before[c][1]), "alternative": before[c][2]},
                  "after": None if after.get(c) is None else {"source": after[c][0], "atlas_coords": list(after[c][1]), "alternative": after[c][2]}} for c in changed[:256]]
        return self.ok({"scene": scene, "node": node, "tool": tool, "touched": len(stamped), "changed": len(changed), "cells": shown, "truncated": len(changed) > 256, "history": "scene"})

    def scenes_current(self, scene):
        known = any(s["path"] == scene for s in self.scenes)
        for s in self.scenes:
            s["current"] = False
        self.entry(scene)["current"] = True
        if not known:
            self.history(scene)

    def select(self, node, scene):
        if self.fault != "busy_commits" and self.drag is not None:
            return
        if scene == self.HOOKS and self.selection != [node]:
            self.world["hooks"] += 1  # The editor refreshes the other layers when a layer is selected.
        self.selection = [node]
        self.edited = node

    # --- TileSet edits ---

    def tile_set_key(self, args):
        built_in = args["path"] == self.MAIN
        return built_in, (self.MAIN if built_in and self.fault != "global_history" else "global"), (self.MAIN if built_in else self.GROUND)

    def source_of(self, args):
        built_in = args["path"] == self.MAIN
        return self.world["sources"][args["source"]]

    def stranded(self, source, margins=None, region=None):
        margins = margins or source["margins"]
        region = region or source["region"]
        columns = (source["texture"][0] - margins[0]) // region[0]
        rows = (source["texture"][1] - margins[1]) // region[1]
        return [t for t in source["tiles"] if t[0] >= columns or t[1] >= rows]

    def tileset_call(self, name, args):
        if self.drag is not None and self.fault != "busy_commits":
            return self.refused("busy", "drag")
        built_in, key, path = self.tile_set_key(args)
        save = args.get("save", True)
        if name == "tileset_atlas_add":
            sid = self.world["next_source"]
            texture = [32, 16] if args["texture"].endswith("blank.png") else [48, 32]

            def add(w):
                w["sources"][sid] = {"name": "", "tiles": [], "margins": [0, 0], "region": [16, 16], "texture": texture, "next": None, "unsaved": not save}
                w["next_source"] = sid + 1
            self.commit(key, "Add a new atlas source", add, save, path)
            return self.ok({"source": sid, "history": "scene" if key != "global" else "global"})
        if built_in and name != "tileset_atlas_set_property":
            return self.refused("bad_argument", "unsupported_here")
        source = self.world["sources"][args["source"]]
        if source["unsaved"]:
            return self.refused("not_editable", "unsaved_source")
        sid = args["source"]
        if name == "tileset_tiles_auto":
            mode = args["mode"]
            if mode == "create_opaque":
                found = [(3, 0), (0, 1), (2, 1)] if sid == 0 else [(0, 0), (1, 0), (2, 0)]
                found = [t for t in found if t not in source["tiles"]]
            elif mode == "remove_transparent":
                found = [t for t in [(3, 1)] if t in source["tiles"]]
            else:
                found = self.stranded(source)
                if not found:
                    return self.refused("conflict", "no_tiles_outside")

            def auto(w):
                tiles = w["sources"][sid]["tiles"]
                if mode == "create_opaque":
                    tiles += found
                else:
                    for t in found:
                        tiles.remove(t)
            self.commit(key, "Create tiles in non-transparent texture regions" if mode == "create_opaque" else "Remove tiles", auto, save, path)
            return self.ok({"created" if mode == "create_opaque" else "removed": [list(t) for t in sorted(found, key=lambda t: (t[1], t[0]))],
                            "created_count" if mode == "create_opaque" else "removed_count": len(found)})
        if name == "tileset_tiles_create":
            new = [tuple(t["atlas_coords"]) for t in args["tiles"]]
            size = args["tiles"][0].get("size", [1, 1])
            new = [(x + dx, y + dy) for x, y in new for dx in range(1) for dy in range(1)]

            def create(w):
                w["sources"][sid]["tiles"] += [t for t in new if t not in w["sources"][sid]["tiles"]]
            self.commit(key, "Create a tile" if size != [1, 1] else "Create tiles", create, save, path)
            return self.ok({"created": [list(t) for t in new], "created_count": len(new)})
        if name == "tileset_tiles_remove":
            for item in args["tiles"]:
                alternative = item.get("alternative", 0)
                if alternative & 0x7000 and self.fault != "alt_flags_remove":
                    return self.refused("bad_argument", "transformed_alternative")
                if alternative not in (0, 1) or tuple(item["atlas_coords"]) not in source["tiles"]:
                    return self.refused("not_found", "tile")
            gone = [tuple(item["atlas_coords"]) for item in args["tiles"]]

            def remove(w):
                for t in gone:
                    w["sources"][sid]["tiles"].remove(t)
            self.commit(key, "Remove tile", remove, save, path)
            return self.ok({"removed_count": len(gone)})
        if name == "tileset_alternative_create":
            def alternative(w):
                w["sources"][sid]["next"] = 2

            def undone(before, after):
                restored = copy.deepcopy(before)
                restored["sources"][sid]["next"] = after["sources"][sid]["next"]  # E38: the next id stays.
                return restored
            self.commit(key, "Create tile alternatives", alternative, save, path, undone)
            return self.ok({"alternative": 1})
        # tileset_atlas_set_property
        prop, value = args["property"], args["value"]
        if built_in:
            def rename(w):
                w["built_name"] = value
            self.commit(key, "Set name", rename, save, path)
            return self.ok({"history": "scene" if key != "global" else "global", "value": value})
        if prop in ("margins", "separation", "texture_region_size") and save and self.fault != "stranded_save":
            stranded = self.stranded(source, value if prop == "margins" else None, value if prop == "texture_region_size" else None)
            if stranded:
                return self.refused("conflict", "tiles_outside_texture")

        def set_value(w):
            w["sources"][sid]["name" if prop == "name" else ("region" if prop == "texture_region_size" else prop)] = value
        self.commit("global", "Set " + prop, set_value, save, self.GROUND)
        return self.ok({"history": "global", "value": value, "tiles_outside_texture": len(self.stranded(self.world["sources"][sid]))})

    # --- The protocol ---

    def request(self, method, params, timeout=0):
        name, args = params["name"], params["arguments"]
        world = self.world
        if name == "host_info":
            return self.ok({"ready": True, "project": {"path": str(self.workspace)}})
        if name == "scene_list_open":
            return self.ok({"scenes": [dict(s) for s in self.scenes]})
        if name == "scene_open":
            self.scenes_current(args["path"])
            return self.ok()
        if name == "scene_close":
            entry = self.entry(args["path"])
            if entry["unsaved"] and not args.get("discard") and self.fault != "close_no_refusal":
                return self.refused("unsaved", "unsaved")
            self.scenes = [s for s in self.scenes if s["path"] != args["path"]]
            self.histories.pop(args["path"], None)
            return self.ok()
        if name == "scene_save":
            self.persist(args["path"], True)
            return self.ok()
        if name == "transaction_revert":
            for path in list(self.files()):
                if path not in self.initial:
                    (self.workspace / path).unlink()
            for path, blob in self.initial.items():
                (self.workspace / path).write_bytes(blob)
            self.histories.clear()
            self.world = self.fresh_world()
            self.drag = None
            self.selection = []
            self.edited = None
            for s in self.scenes:
                s["unsaved"] = False
            return self.ok()
        if name == "editor_history":
            history = self.listing(args["scene"])
            entry = next((s for s in self.scenes if s["path"] == args["scene"]), None)
            return self.ok({**history, "unsaved": bool(entry and entry["unsaved"]), "global": {**self.listing("global"), "unsaved": False}})
        if name in ("editor_undo", "editor_redo"):
            key = "global" if args.get("resource") else args["scene"]
            history = self.history(key)
            path = self.GROUND if args.get("resource") else args["scene"]
            if name == "editor_undo":
                self.apply_slice(key, history["steps"][history["position"]][0])
                history["position"] -= 1
            else:
                history["position"] += 1
                self.apply_slice(key, history["steps"][history["position"]][1])
            if self.fault == "hooks_update" and args["scene"] == self.HOOKS:
                self.world["hooks"] += 1
            self.persist(path, args.get("save", False))
            if self.fault == "undo_mismatch" and name == "editor_undo":
                with self.local(path).open("ab") as handle:
                    handle.write(b"; wrong\n")
            return self.ok()
        if name == "node_get_property":
            return self.ok({"value": self.world["hooks"]})
        if name == "tilemap_cells":
            scene, node = args["scene"], args["node"]
            if node == "Legacy":
                return self.refused("unsupported", "deprecated_tile_map")
            cells = self.world["layers"][scene].get(node, {})
            inactive = not self.entry(scene)["current"]
            visible = node not in self.HIDDEN
            if self.fault == "hidden_walk" and inactive and node == "Overlay/Under":
                visible = True
            foreign = node == "HolderEditable/Inner"
            ordered = sorted(cells, key=lambda c: (c[1], c[0]))
            return self.ok({"total": len(ordered), "enabled": node != "Disabled", "visible": visible,
                            "cells": [{"cell": list(c), "source": cells[c][0], "atlas_coords": list(cells[c][1]), "alternative": cells[c][2]} for c in ordered[:args.get("limit", 1000)]],
                            "tile_set": {"read_only": foreign, "in_scene": node == "Built"}})
        if name == "tileset_info":
            if args["path"] == self.MAIN:
                sources = [{"id": 0, "name": world["built_name"], "tiles_outside_texture": 0}]
                return self.ok({"in_scene": True, "read_only": False, "history": "scene", "open": True, "sources": sources})
            sources = [{"id": sid, "name": s["name"], "margins": s["margins"], "tiles_outside_texture": len(self.stranded(s))} for sid, s in sorted(world["sources"].items())]
            data = {"in_scene": False, "read_only": False, "history": "global", "open": False, "sources": sources}
            if "source" in args:
                data["tiles"] = [{"atlas_coords": list(t), "alternatives": [0]} for t in sorted(world["sources"][args["source"]]["tiles"])]
            return self.ok(data)
        if name in ("tilemap_paint", "tilemap_paint_terrain"):
            return self.stroke(name, args)
        if name.startswith("tileset_"):
            return self.tileset_call(name, args)
        if name == "rah_test_tiles":
            action = args["action"]
            if action == "random_seed":
                world["stream"] = args["seed"]
            elif action == "random_draw":
                world["stream"] = (world["stream"] * 1103515245 + 12345) % 2147483648
                return self.ok({"value": world["stream"]})
            elif action == "drag_begin":
                terrain = bool(args.get("terrain"))
                self.scenes_current(args["scene"])
                self.selection, self.edited = [args["node"]], args["node"]
                (ax, ay), (bx, by) = args["points"][0], args["points"][-1]
                cells = {(x, ay): (1 if terrain else 0, (0, 0), 0) for x in range(min(ax, bx), max(ax, bx) + 1)}
                self.drag = {"terrain": terrain, "scene": args["scene"], "node": args["node"], "before": self.slice_of(args["scene"]), "cells": cells}
                self.world["layers"][args["scene"]][args["node"]].update(cells)
            elif action == "drag_end":
                drag, self.drag = self.drag, None
                if drag:
                    after = self.slice_of(drag["scene"])
                    history = self.history(drag["scene"])
                    history["actions"].append("Paint terrain" if drag["terrain"] else "Paint tiles")
                    history["steps"].append((drag["before"], after))
                    history["position"] = len(history["actions"]) - 1
                    self.persist(drag["scene"], False)
            elif action == "preview_queue":
                self.previews = getattr(self, "previews", 0) + args["count"]
                return self.ok({"queued": args["count"]})
            elif action == "preview_state":
                return self.ok({"previews_done": 1 if self.fault == "preview_done" else 0})
            elif action == "state":
                return self.ok({"tiles_dragging": bool(self.drag and not self.drag["terrain"]), "terrains_dragging": bool(self.drag and self.drag["terrain"]),
                                "atlas_dragging": False, "edited_layer": self.edited, "selection": list(self.selection)})
            return self.ok()
        return self.ok()

    def close(self):
        self.closed = True
        self.stderr.append("[rah] the sandbox exited on shutdown (exit code " + ("3221225477" if self.fault == "exit_crash" else "0") + ")")
        return 0


class TileGuardSuiteTests(unittest.TestCase):
    def run_suite(self, fault=None):
        data = reference.load_cases()
        clients, starts = [], []
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)

            def start(cfg, project, data_root, session, **kwargs):
                client = TileGuardClient(project, root / session, fault)
                clients.append(client)
                starts.append(kwargs)
                return client

            (root / "gate").mkdir()
            with patch.object(gates, "start_client", side_effect=start), patch.object(gates, "initialize"), \
                    patch.object(gates.time, "sleep"), \
                    patch.object(gates.rah_reference, "dump_structures", return_value=({"files": {}}, "")):
                problems = gates.differential_tile_guards(SimpleNamespace(work=root), root / "gate", data)
        self.assertTrue(all(client.closed for client in clients))
        return problems, clients, starts

    def test_a_correct_pipeline_passes_every_section_in_two_sandboxes(self):
        problems, clients, starts = self.run_suite()
        self.assertEqual(problems, [])
        self.assertEqual(len(clients), 2)
        # Both sandboxes run with the test tools the busy and random-sequence checks need.
        for kwargs in starts:
            self.assertIs(kwargs.get("test_tools"), True)
            self.assertEqual(kwargs.get("env_overlay"), {"RAH_TEST_TOOLS": "1"})

    def test_each_failure_is_reported_under_its_section(self):
        for fault, expected in (("wrap", "limits: tilemap_paint: expected bad_argument, got None"),
                                ("limits_dirty", "limits: a brush stamped past the edge (paint) recorded history, changed cells or changed the scene file"),
                                ("busy_commits", "busy"),
                                ("global_stream", "random stream: a seeded tiles stroke changed the editor's global random sequence"),
                                ("hooks_update", "erased cells: saving a scene ran the update of a scripted layer nobody erased from"),
                                ("close_no_refusal", "built-in field"),
                                ("global_history", "built-in field: the edit is not one action of the scene's history alone"),
                                ("hidden_walk", "hidden layers: Overlay/Under reads visible=true with its scene inactive"),
                                ("stranded_save", "stranded tiles"),
                                ("exit_crash", "the editor did not exit cleanly"),
                                ("alt_flags_remove", "atlas sources: tileset_tiles_remove: expected bad_argument"),
                                ("alt_flags_paint", "atlas sources: tilemap_paint: expected bad_argument"),
                                ("alt_flags_terrain", "atlas sources: tilemap_paint_terrain: expected bad_argument"),
                                ("staged_dirty", "refused strokes: a press and a motion inside the range, then a stamp past the edge changed the layer's cells, the scene file, a history or the script's update count"),
                                ("staged_values", "refused strokes: a press and a motion inside the range, then a stamp past the edge changed the layer's cells"),
                                ("preview_done", "previews: a preview came back in a headless sandbox"),
                                ("undo_mismatch", "undo: the first undo did not remove the second layer's stroke only")):
            with self.subTest(fault=fault):
                problems, _, _ = self.run_suite(fault)
                self.assertTrue(any(expected in problem for problem in problems), (fault, problems))

    def test_the_diagnostics_allowance_covers_only_the_stranded_tile_probe(self):
        data = reference.load_cases()
        stock = "ERROR: Cannot create tile. The tile is outside the texture"
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)

            def run(label_with_error):
                def start(cfg, project, data_root, session, **kwargs):
                    client = TileGuardClient(project, root / (session + label_with_error), None)
                    if session.endswith(label_with_error):
                        client.stderr.append(stock)
                    return client
                with patch.object(gates, "start_client", side_effect=start), patch.object(gates, "initialize"), \
                        patch.object(gates.time, "sleep"), \
                        patch.object(gates.rah_reference, "dump_structures", return_value=({"files": {}}, "")):
                    return gates.differential_tile_guards(SimpleNamespace(work=root), root / ("gate-" + label_with_error), data)
            self.assertEqual(run("stranded"), [])
            problems = run("main")
            self.assertTrue(any(problem.startswith("main: unexpected diagnostics") for problem in problems), problems)

    def test_gate_reports_tile_guard_failures_and_passes_when_clean(self):
        for guards, passed in (([], True), (["undo and redo: the second undo did not restore every byte"], False)):
            with self.subTest(guards=guards):
                used = gates.rah_diff.ExpectedDifference("M2-OPS-D2", "*", "res://*", re.compile("^/actions$"))
                outcome = dict(id="case", operation="add", status="passed", problems=[],
                               matched_ids={"M2-OPS-D2"}, rule_counts={used: 1})
                with tempfile.TemporaryDirectory() as folder:
                    root = Path(folder)
                    (root / "stock").mkdir()
                    (root / "stock" / gates.CONSOLE_EXE).touch()
                    with patch.object(gates.rah_diff, "load_expected_differences", return_value=[used]), \
                            patch.object(gates, "differential_case", return_value=outcome), \
                            patch.object(gates, "differential_file_case", return_value=outcome), \
                            patch.object(gates, "differential_safety", return_value=[]), \
                            patch.object(gates, "differential_animation_guards", return_value=[]), \
                            patch.object(gates, "differential_art_guards", return_value=[]), \
                            patch.object(gates, "differential_tile_guards", return_value=guards), \
                            patch("builtins.print"), \
                            patch.object(gates, "record") as record:
                        gates.gate_differential(SimpleNamespace(work=root), root)
                self.assertIs(record.call_args.args[1], passed)
                self.assertIn("tile guards " + ("ok" if passed else "1 problem(s)"), record.call_args.args[2])


class ReviewRoundCaseTests(unittest.TestCase):
    """The step 4 review round: overlays, result assertions and the cases that use them."""

    def cases(self):
        data = reference.load_cases()
        return data, {c["id"]: c for c in data["cases"]}

    def test_bridge_overlay_copies_the_real_add_on_with_deterministic_sidecars(self):
        data, cases = self.cases()
        case = cases["files-delete-addons-folder-refused"]
        self.assertEqual(case["overlay"], {"bridge/addons/rah_bridge": "addons/rah_bridge"})
        with tempfile.TemporaryDirectory() as folder:
            first = reference.fresh_project(data, Path(folder) / "one", case)
            second = reference.fresh_project(data, Path(folder) / "two", case)
            plain = reference.fresh_project(data, Path(folder) / "plain", cases["files-rename-folder"])
            real = Path(__file__).resolve().parents[2] / "bridge/addons/rah_bridge"
            self.assertTrue((first / "addons/rah_extra/plugin.cfg").is_file(), "the sibling add-on stays")
            self.assertFalse((plain / "addons/rah_bridge").exists())
            scripts = sorted(real.glob("*.gd"))
            self.assertTrue(scripts)
            for script in scripts:
                self.assertEqual((first / "addons/rah_bridge" / script.name).read_bytes(), script.read_bytes())
                uid = (first / "addons/rah_bridge" / (script.name + ".uid")).read_text(encoding="utf-8")
                self.assertRegex(uid, r"^uid://[a-y0-8]+\n$")
                self.assertEqual(uid, (second / "addons/rah_bridge" / (script.name + ".uid")).read_text(encoding="utf-8"))
            self.assertEqual(len({(first / "addons/rah_bridge" / (s.name + ".uid")).read_text() for s in scripts}), len(scripts))
            self.assertEqual(reference.project_files(first), reference.project_files(second))
            with self.assertRaises(ValueError):
                reference.apply_overlay(Path(folder) / "one", {"bridge": "../outside"})

    def test_result_assertions_check_values_and_contained_objects(self):
        result = {"unrewritten_references": [{"file": "res://a.gd", "path": "res://x.tres", "spelling": "../x.tres", "line": 2}],
                  "unrewritten_references_scan": {"incomplete": False, "skipped_total": 0}}
        good = {"unrewritten_references": {"contains": [{"file": "res://a.gd", "spelling": "../x.tres"}]},
                "unrewritten_references_scan.incomplete": False, "unrewritten_references_scan.skipped_total": 0}
        self.assertEqual(gates.differential_result_problems(good, result), [])
        self.assertEqual(gates.differential_result_problems(None, result), [])
        self.assertEqual(len(gates.differential_result_problems({"unrewritten_references": {"contains": [{"file": "res://b.gd"}]}}, result)), 1)
        self.assertEqual(len(gates.differential_result_problems({"unrewritten_references": {"contains": [{"spelling": "x.tres"}]}}, result)), 1)
        self.assertEqual(len(gates.differential_result_problems({"unrewritten_references_scan.incomplete": True}, result)), 1)
        self.assertEqual(len(gates.differential_result_problems({"missing.key": 1}, result)), 1)
        self.assertEqual(len(gates.differential_result_problems({"unrewritten_references": {"contains": [{"file": "res://a.gd"}]}}, {})), 1)

    def test_new_cases_carry_their_reasons_overlays_and_assertions(self):
        _, cases = self.cases()
        protected = {"files-delete-addons-folder-refused": "file_delete", "files-rename-addons-folder-refused": "file_rename",
                     "files-move-addons-folder-refused": "file_move"}
        for cid, operation in protected.items():
            self.assertEqual((cases[cid]["operation"], cases[cid]["expected"], cases[cid]["expected_reason"]),
                             (operation, "bad_argument", "protected_descendant"), cid)
            self.assertIn("overlay", cases[cid])
        for cid in ("files-rename-sibling-addon-with-bridge", "files-move-sibling-addon-with-bridge", "files-delete-sibling-addon-with-bridge"):
            self.assertEqual(cases[cid]["expected"], "ok", cid)
            self.assertIn("overlay", cases[cid])
        sidecars = {"files-duplicate-uid-target-refused": ".uid", "files-duplicate-import-target-refused": ".import",
                    "files-duplicate-existing-sidecar-target-refused": ".uid", "files-rename-uid-name-refused": ".uid",
                    "files-rename-import-name-refused": ".import"}
        for cid, suffix in sidecars.items():
            case = cases[cid]
            self.assertEqual((case["expected"], case["expected_reason"]), ("bad_argument", "sidecar_target"), cid)
            self.assertTrue((case["arguments"].get("to") or case["arguments"]["name"]).endswith(suffix), cid)
        self.assertEqual({".uid", ".import"}, set(sidecars.values()))
        relative = cases["files-rename-resource-relative-reference"]["assert_result"]
        self.assertIn({"file": "res://scripts/loader.gd", "path": "res://data/stats.tres", "spelling": "../data/stats.tres"},
                      relative["unrewritten_references"]["contains"])
        self.assertIs(relative["unrewritten_references_scan.incomplete"], False)

    def test_sibling_addon_is_a_real_folder_next_to_the_bridge_path(self):
        data, cases = self.cases()
        files = reference.project_files(reference.fixture_root(data, cases["files-rename-sibling-addon-with-bridge"]))
        self.assertIn("res://addons/rah_extra/plugin.cfg", files)
        self.assertNotIn("res://addons/rah_bridge/plugin.cfg", files)
        self.assertIn("res://scripts/loader.gd.uid", files)


if __name__ == "__main__":
    unittest.main(verbosity=2)
