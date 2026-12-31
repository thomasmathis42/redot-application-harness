"""Cross-release checks use the same API dump shape as the stock editor."""

import copy
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from gates.upstream import _probe, api_changes, gate_upstream, probe_changes


class UpstreamTests(unittest.TestCase):
    def setUp(self):
        self.api = {
            "redot_header": {"version_major": 26, "version_minor": 3, "precision": "single"},
            "header": {"version_minor": 5},
            "classes": [
                {"name": "EditorPlugin", "inherits": "Node",
                 "methods": [{"name": "add_control_to_dock", "hash": 3,
                              "arguments": [{"name": "slot", "type": "int"}, {"name": "control", "type": "Control"}]}],
                 "properties": [{"name": "active", "type": "bool"}],
                 "signals": [{"name": "changed"}]},
                {"name": "RenderingServer", "enums": [{"name": "Flags", "values": [{"name": "SPECULAR", "value": 16}]}]},
            ],
            "builtin_classes": [{"name": "Vector2", "operators": [
                {"name": "*", "right_type": "float", "return_type": "Vector2"},
                {"name": "*", "right_type": "Vector2", "return_type": "Vector2"}]}],
            "singletons": [{"name": "EditorInterface", "type": "EditorInterface"}],
            "utility_functions": [{"name": "print", "hash": 1}],
        }
        self.new = copy.deepcopy(self.api)

    def test_additions_and_reordering(self):
        self.new["redot_header"]["version_minor"] += 1
        self.new["classes"][0]["methods"].insert(0, {"name": "add_dock", "hash": 7})
        self.new["classes"][1]["enums"][0]["values"].append({"name": "ALBEDO", "value": 32})
        self.new["classes"].append({"name": "EditorDock"})
        self.new["classes"].reverse()
        self.new["builtin_classes"][0]["operators"].reverse()
        self.assertEqual(api_changes(self.api, self.new), [])

    def test_reassigned_value_and_missing_entries(self):
        self.new["classes"][1]["enums"][0]["values"][0]["value"] = 32
        del self.new["classes"][0]["signals"]
        self.new["classes"][0]["inherits"] = "EditorDock"
        self.new["classes"][0]["properties"][0]["type"] = "int"
        self.new["singletons"].clear()
        self.new["utility_functions"][0]["hash"] += 1
        self.new["builtin_classes"][0]["operators"].pop()
        changes = api_changes(self.api, self.new)
        for key in ("SPECULAR", "changed", "inherits", "active", "EditorInterface", "print", "operators"):
            self.assertTrue(any(key in item for item in changes), key)

    def test_signature_and_hash_changes(self):
        method = self.new["classes"][0]["methods"][0]
        method["arguments"].reverse()
        self.assertIn("add_control_to_dock", api_changes(self.api, self.new)[0])
        method["arguments"].reverse()
        method["hash"] = 5
        self.assertIn("add_control_to_dock", api_changes(self.api, self.new)[0])

    def test_invalid_or_duplicate_surface(self):
        for broken in ({}, {"classes": []}, {**self.api, "classes": self.api["classes"] * 2}):
            with self.subTest(broken=broken), self.assertRaises(RuntimeError):
                api_changes(self.api, broken)

    def test_precision_and_removed_class(self):
        self.new["redot_header"]["precision"] = "double"
        self.new["classes"].pop()
        changes = api_changes(self.api, self.new)
        self.assertTrue(any("RenderingServer" in c for c in changes))
        self.assertTrue(any("precision" in c for c in changes))

    def test_requires_explicit_stock_candidate(self):
        with self.assertRaisesRegex(RuntimeError, "upstream-editor"):
            gate_upstream(None, Path(), None)
        self.new["classes"].append({"name": "RAHRegistry"})
        with self.assertRaisesRegex(RuntimeError, "stock builds"):
            api_changes(self.api, self.new)

    def test_layout_and_constructor_changes(self):
        self.api["builtin_class_member_offsets"] = [{"build_configuration": "float_64", "classes": [
            {"name": "Vector2", "members": [{"member": "x", "offset": 0}, {"member": "y", "offset": 4}]}]}]
        self.api["builtin_classes"][0]["constructors"] = [{"index": 0}, {"index": 1}]
        new = copy.deepcopy(self.api)
        new["builtin_class_member_offsets"][0]["classes"][0]["members"][1]["offset"] = 8
        new["builtin_classes"][0]["constructors"].pop()
        changes = api_changes(self.api, new)
        self.assertTrue(any("members.y changed offset" in c for c in changes))
        self.assertTrue(any("constructors.1 removed" in c for c in changes))

    def test_wrapper_preserves_targets_but_breaks_current_root_discovery(self):
        before = {"parent": "TabContainer", "root": "dock:Adapter Fixture", "methods": {"stamp_note": [4, 1]}}
        self.assertEqual(probe_changes(before, before), [])
        wrapped = dict(before, parent="EditorDock")
        self.assertIn("EditorDock", probe_changes(before, wrapped)[0])
        self.assertTrue(probe_changes(before, dict(before, methods={})))
        self.assertTrue(probe_changes(before, dict(before, root="dock:Other")))

    def test_probe_requires_output_and_orderly_exit(self):
        marker = "RAH upstream fixture quit\n"
        report = {"parent": "TabContainer", "root": "dock:Adapter Fixture", "methods": {"stamp_note": []}}

        def run(cmd, project, env, timeout, *, merge_output):
            self.assertTrue(merge_output)
            (project / "probe.json").write_text(json.dumps(report), encoding="utf-8")
            (project / "stamped.txt").write_bytes(data)
            return code, output

        with tempfile.TemporaryDirectory() as folder, patch("gates.upstream.run_bounded", run):
            for code, output, data in [(0, "", b"v1:first"), (0, marker, b"wrong"),
                                       (0, "ERROR: bad\n" + marker, b"v1:first"),
                                       (3221225477, marker, b"v1:first"), (-999, marker, b"v1:first")]:
                with self.subTest(code=code, output=output), self.assertRaises(RuntimeError):
                    _probe(Path("editor"), Path(folder), "candidate", {})
            code, output, data = 0, marker, b"v1:first"
            self.assertEqual(_probe(Path("editor"), Path(folder), "candidate", {}), report)
