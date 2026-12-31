#!/usr/bin/env python3
"""Pure-Python checks for the protocol gate; no editor or launcher is started."""

import contextlib
import hashlib
import io
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_gates as gates  # noqa: E402


class ProtocolHelpersTests(unittest.TestCase):
    def test_schema_missing_extra_required_and_default_arguments(self):
        for name, names in gates.M1_ARGUMENTS.items():
            required = ["path"] if name in ("scene_read", "resource_read", "config_warnings") else []
            schema = {"properties": {key: {"default": None} for key in names}, "required": required}
            self.assertEqual(gates.protocol_schema_problems(name, schema), [])
            for key in names:
                with self.subTest(tool=name, missing=key):
                    missing = {**schema, "properties": {k: v for k, v in schema["properties"].items() if k != key}}
                    self.assertIn(name + " argument names differ", gates.protocol_schema_problems(name, missing))
                if key not in required:
                    missing_default = {**schema, "properties": {**schema["properties"], key: {}}}
                    self.assertIn(name + " optional argument lacks default",
                                  gates.protocol_schema_problems(name, missing_default))
            extra = {**schema, "properties": {**schema["properties"], "unexpected": {"default": None}}}
            self.assertIn(name + " argument names differ", gates.protocol_schema_problems(name, extra))
            wrong_required = {**schema, "required": [] if required else ["unexpected"]}
            self.assertIn(name + " required arguments differ", gates.protocol_schema_problems(name, wrong_required))

    def test_snapshot_hashes_all_files_except_root_cache(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / ".godot").mkdir()
            (root / ".godot/cache").write_bytes(b"cache")
            (root / "art").mkdir()
            sidecar = root / "art/dot.png.import"
            sidecar.write_bytes(b"sidecar")
            before = gates.protocol_snapshot(root)
            self.assertEqual(before, {"art/dot.png.import": hashlib.sha256(b"sidecar").hexdigest()})
            (root / ".godot/cache").write_bytes(b"changed")
            self.assertEqual(gates.protocol_snapshot(root), before)
            sidecar.write_bytes(b"changed")
            self.assertNotEqual(gates.protocol_snapshot(root), before)
            sidecar.write_bytes(b"sidecar")
            (root / "extra.gd").write_bytes(b"new")
            self.assertNotEqual(gates.protocol_snapshot(root), before)
            (root / "extra.gd").unlink()
            sidecar.unlink()
            self.assertNotEqual(gates.protocol_snapshot(root), before)

    def test_dependency_probes_are_prepared_before_launch_and_report_no_values(self):
        class Client:
            closed = False

            def __init__(self):
                self.calls = []

            def request(self, method, params, timeout=120):
                self.calls.append(params)
                if params["name"] == "host_info":
                    return {"result": {"structuredContent": {"ready": True}}}
                # A generic load error must not be mistaken for confinement.
                return {"result": {"isError": True, "structuredContent": {"details": {"code": "load_failed"}}}}

            def close(self):
                self.closed = True
                return 0

        client = Client()

        def start(cfg, project, data, session):
            for name in ("outside", "traversal"):
                self.assertTrue((project / "bad" / (name + ".tscn")).is_file())
            absolute = (project / "bad/outside.tscn").read_text()
            self.assertIn(json.dumps((project.parent / "outside.png").as_posix()), absolute)
            self.assertIn("res://../x.png", (project / "bad/traversal.tscn").read_text())
            return client

        with tempfile.TemporaryDirectory() as tmp, patch.object(gates, "start_client", side_effect=start), \
                patch.object(gates, "initialize"):
            problems = gates.protocol_dependency_problems(None, Path(tmp))
            self.assertEqual(len(problems), 13)
            self.assertNotIn(str(tmp), "; ".join(problems))
        self.assertTrue(client.closed)
        self.assertEqual([p["name"] for p in client.calls],
                         ["host_info"] + ["scene_read", "resource_read", "config_warnings"] * 2 +
                         ["script_validate"] * 4 + ["script_write"] * 3)
        self.assertIn('preload("../../outside.gd")', client.calls[-7]["arguments"]["source"])
        for first in (-6, -3):
            self.assertIn('uses Ink, "user://stroke.gd"', client.calls[first]["arguments"]["source"])
            self.assertIn('ResourceLoader.load_threaded_request("user://palette.tres")',
                          client.calls[first + 1]["arguments"]["source"])
            self.assertIn('"%s" % ResourceLoader.load_threaded_request("user://ink.tres")',
                          client.calls[first + 2]["arguments"]["source"])

    def test_gate_snapshots_surround_first_tool_call_and_detect_other_file_writes(self):
        class Client:
            def request(self, method, params=None, timeout=120):
                if method == "tools/list":
                    return {"result": {"tools": [{"name": "host_info"}, {"name": "guide"}]}}
                if params["name"] == "host_info":
                    return {"result": {"structuredContent": {"project": {"path": str(workspace)}}}}
                # Even an unknown-argument probe is an M1 call and must be covered.
                (workspace / "other.txt").write_text("workspace mutation")
                (project / "other.txt").write_text("fixture mutation")
                return {"result": {"structuredContent": {}}}

            def close(self):
                return 0

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            workspace = root / "workspace"
            workspace.mkdir()
            project = gates.fresh_fixture(root, "project", "read_surface")
            records = []
            with patch.object(gates, "fresh_fixture", return_value=project), \
                    patch.object(gates, "start_client", return_value=Client()), patch.object(gates, "initialize"), \
                    patch.object(gates, "record", side_effect=lambda *r: records.append(r)):
                gates.gate_protocol(None, root)
            self.assertIn("protocol workspace changed", records[0][2])
            self.assertIn("protocol fixture copy changed", records[0][2])

    def test_gate_checks_exact_log_cursors_and_dropped_counts(self):
        class Client:
            def __init__(self, mode):
                self.mode = mode
                self.sequence = 10
                self.reads = []

            def request(self, method, params=None, timeout=120):
                if method == "tools/list":
                    descriptors = [{"name": "host_info"}]
                    for name in ("log_mark", "log_read"):
                        descriptors.append({"name": name, "annotations": {
                            "readOnlyHint": True, "destructiveHint": False, "openWorldHint": False,
                            "idempotentHint": name != "log_mark"},
                            "_meta": {"rah/contexts": ["data", "gpu"]}, "inputSchema": {
                            "type": "object", "additionalProperties": False,
                            "properties": {key: {"default": None} for key in gates.M1_ARGUMENTS[name]}}})
                    return {"result": {"tools": descriptors}}
                args = params["arguments"]
                if "rah_unknown_argument" in args:
                    return {"error": {"code": -32602, "message": "rah_unknown_argument"}}
                name = params["name"]
                if name == "host_info":
                    data = {"project": {"path": str(workspace)}}
                elif name == "log_mark":
                    data = {"seq": self.sequence}
                    self.sequence += 1
                else:
                    self.reads.append(args)
                    if args.get("errors_only"):
                        data = {"lines": [], "next": self.sequence, "dropped": 0}
                        if self.mode == "old_filter_cursor":
                            data["next"] = args["since"]
                    else:
                        line = {"seq": 10, "text": "RAH mark 10: protocol-gate-mark", "error": False}
                        data = {"lines": [line], "next": 11, "dropped": 0}
                        if self.mode == "extra_line":
                            data["lines"].append(line)
                        if self.mode == "wrong_next":
                            data["next"] = 10
                    if self.mode == "dropped":
                        data["dropped"] = 1
                return {"result": {"structuredContent": data}}

            def close(self):
                return 0

        cases = (("correct", None), ("extra_line", "log_read mark line differs"),
                 ("wrong_next", "log_read mark cursor differs"), ("dropped", "log_read mark dropped differs"),
                 ("old_filter_cursor", "log_read filtered scan cursor differs"))
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            workspace = root / "workspace"
            workspace.mkdir()
            for mode, expected in cases:
                client = Client(mode)
                records = []
                with self.subTest(mode=mode), patch.object(gates, "start_client", return_value=client), \
                        patch.object(gates, "initialize"), \
                        patch.object(gates, "record", side_effect=lambda *r: records.append(r)):
                    gates.gate_protocol(None, root)
                    if expected:
                        self.assertIn(expected, records[0][2])
                    else:
                        self.assertNotIn("log_read ", records[0][2])
                    self.assertEqual(client.reads, [{"since": 10, "limit": 1},
                                     {"since": 10, "errors_only": True, "limit": 1},
                                     {"since": 10 if mode == "old_filter_cursor" else 12,
                                      "errors_only": True, "limit": 1}])

    def test_resource_addresses_are_not_absolute_paths(self):
        data = {"path": "res://player/player.tscn::RectangleShape2D_body", "uid": "uid://example"}
        self.assertFalse(gates.protocol_has_path(data))
        self.assertFalse(gates.protocol_has_path({"text": json.dumps(data)}))

    def test_drive_paths_in_nested_results_and_text(self):
        # Construct test input at runtime; no machine paths are stored in this file.
        drive = chr(65) + ":" + chr(92) + "<folder>" + chr(92) + "file"
        for value in (drive, drive.replace(chr(92), "/")):
            self.assertTrue(gates.protocol_has_path({"nested": [{"text": value}]}))
            self.assertTrue(gates.protocol_has_path({"text": json.dumps({"path": value})}))

    def test_unc_paths(self):
        unc = chr(92) * 2 + "<host>" + chr(92) + "<share>"
        self.assertTrue(gates.protocol_has_path(unc))
        self.assertTrue(gates.protocol_has_path(unc.replace(chr(92), "/")))

    def test_host_info_exemptions_do_not_exempt_logs(self):
        drive = chr(65) + ":/<folder>/file"
        data = {"project": {"path": drive}, "paths": {"temp": drive}}
        reply = {"structuredContent": data, "content": [{"text": json.dumps(data)}]}
        self.assertFalse(gates.protocol_has_path(reply, True))
        self.assertTrue(gates.protocol_has_path(reply))
        reply["late_log"] = [{"text": drive}]
        self.assertTrue(gates.protocol_has_path(reply, True))

    def test_json_escape_sequences_are_not_unc_paths(self):
        self.assertFalse(gates.protocol_has_path({"text": json.dumps({"text": "one\ntwo\nthree"})}))

    def test_error_details_from_structured_and_legacy_text(self):
        self.assertEqual(gates.protocol_error_code({"structuredContent": {"details": {"code": "bad_path"}}}), "bad_path")
        result = {"content": [{"text": 'refused\ndetails: {"code":"not_found"}\nlog follows'}]}
        self.assertEqual(gates.protocol_error_code(result), "not_found")
        self.assertIsNone(gates.protocol_error_code({"content": [{"text": "refused"}]}))

    def test_fixture_default_and_named_copy(self):
        with tempfile.TemporaryDirectory() as tmp:
            minimal = gates.fresh_fixture(Path(tmp), "minimal-copy")
            surface = gates.fresh_fixture(Path(tmp), "surface-copy", "read_surface")
            self.assertIn("RAH Fixture Minimal", (minimal / "project.godot").read_text())
            self.assertIn("RAH Fixture Read Surface", (surface / "project.godot").read_text())

    def test_test_tools_are_hidden_even_with_parent_environment_enabled(self):
        class Client:
            def request(self, method, params=None, timeout=120):
                if method == "tools/list":
                    return {"result": {"tools": [{"name": "rah_test_probe"}]}}
                return {"result": {"structuredContent": {}}}

            def close(self):
                return 0

        records = []
        with tempfile.TemporaryDirectory() as tmp, \
                patch.object(gates, "start_client", return_value=Client()) as start, \
                patch.object(gates, "initialize"), \
                patch.object(gates, "record", side_effect=lambda *r: records.append(r)):
            gates.gate_protocol(None, Path(tmp))
        self.assertEqual(start.call_args.kwargs["env_overlay"], {"RAH_TEST_TOOLS": "1"})
        self.assertFalse(start.call_args.kwargs.get("test_tools", False))
        self.assertIn("test tools exposed without launcher flag", records[0][2])

    def test_m0_missing_tools_and_timeout_both_close_client(self):
        class Client:
            def __init__(self, fail):
                self.fail = fail
                self.closed = False

            def request(self, method, params=None, timeout=120):
                if self.fail:
                    raise RuntimeError("simulated timeout")
                if method == "tools/list":
                    return {"result": {"tools": [{"name": "host_info"}]}}
                return {"result": {"structuredContent": {"server": "rah"}}}

            def close(self):
                self.closed = True
                return 0

        for fail in (False, True):
            client = Client(fail)
            records = []
            with tempfile.TemporaryDirectory() as tmp, patch.object(gates, "start_client", return_value=client), \
                    patch.object(gates, "initialize"), patch.object(gates, "record", side_effect=lambda *r: records.append(r)), \
                    contextlib.redirect_stdout(io.StringIO()):
                gates.gate_protocol(None, Path(tmp))
            self.assertTrue(client.closed)
            self.assertFalse(records[0][1])
            if fail:
                self.assertIn("inconclusive", records[0][2])
            else:
                for name in gates.M1_TOOLS:
                    self.assertIn("missing tool " + name, records[0][2])
                self.assertNotIn("inconclusive", records[0][2])

    def test_guide_doc_check_verifies_default_toc_and_full_section_all(self):
        raw = (gates.REPO / "skill/guide.md").read_bytes().replace(b"\r\n", b"\n")
        full_text = raw.decode("utf-8")
        sections = [ln[3:].strip() for ln in full_text.splitlines() if ln.startswith("## ")]
        digest = hashlib.sha256(raw).hexdigest()[:16]

        for toc_text, expect_fail in (("# Preamble\n\n## Sections\n- One\n", False), (full_text, True)):
            class Client:
                def __init__(self):
                    self.guide_calls = []

                def request(self, method, params=None, timeout=120):
                    if method == "tools/list":
                        return {"result": {"tools": [{"name": "host_info"}, {"name": "guide"}]}}
                    if params["name"] == "host_info":
                        return {"result": {"structuredContent": {"docs": {"guide": digest}}}}
                    if params["name"] == "guide":
                        args = params.get("arguments", {})
                        self.guide_calls.append(args)
                        if args.get("section") == "all":
                            return {"result": {"structuredContent": {"text": full_text, "sections": sections}}}
                        return {"result": {"structuredContent": {"text": toc_text, "sections": sections}}}
                    return {"result": {"structuredContent": {}}}

                def close(self):
                    return 0

            client = Client()
            records = []
            with tempfile.TemporaryDirectory() as tmp, patch.object(gates, "start_client", return_value=client), \
                    patch.object(gates, "initialize"), patch.object(gates, "record", side_effect=lambda *r: records.append(r)):
                gates.gate_protocol(None, Path(tmp))
            self.assertIn({}, client.guide_calls)
            self.assertIn({"section": "all"}, client.guide_calls)
            if expect_fail:
                self.assertIn("guide default text should be a compact TOC", records[0][2])
            else:
                self.assertNotIn("guide default", records[0][2])
                self.assertNotIn("guide(section='all')", records[0][2])
                self.assertNotIn("guide tool text hash", records[0][2])


if __name__ == "__main__":
    unittest.main(verbosity=2)
