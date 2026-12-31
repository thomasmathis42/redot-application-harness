"""Adversarial checks for the optional native Cubism gate; no licensed fixtures."""
import copy
import os
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_gates as gates


def descriptors():
    tools = {}
    for name in gates.CUBISM_TOOLS:
        write = name == "cubism_import_model"
        props = {"path": {"type": "string"}}
        if write:
            options = {key: {"type": "integer" if type(value) is int else "boolean", "default": value}
                       for key, value in gates.CUBISM_OPTIONS.items()}
            options["rendering/mask_quality"]["enum"] = [0, 1, 2]
            options["motions/convert_to_redot_animation"]["enum"] = [False]
            props.update(destination={"type": "string"}, options={"type": "object", "additionalProperties": False,
                                                                 "properties": options, "required": []})
        tools[name] = {"inputSchema": {"type": "object", "additionalProperties": False, "properties": props,
                       "required": ["path", "destination"] if write else ["path"]},
                       "annotations": {} if write else {"readOnlyHint": True},
                       "_meta": {"rah/contexts": ["data", "gpu", "live"], "rah/requires": []}}
    return tools


class CubismGateTests(unittest.TestCase):
    def test_rah_diagnostics_reject_nonfatal_warnings_through_shutdown_and_stderr(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            log = root / "sandbox-1.log"
            log.write_text("Redot started\nCubism gate editor quit\n")
            gates.cubism_rah_diagnostics(root, ["[rah] sandbox exited"])
            for warning in ("WARNING: nonfatal diagnostic", "ERROR: failure", "ObjectDB instances leaked",
                            "\x1b[33mWARNING: nonfatal diagnostic\x1b[0m", "warning: nonfatal diagnostic"):
                for prefix in ("", "Cubism gate editor quit\n"):
                    log.write_text(prefix + warning)
                    with self.subTest(warning=warning, prefix=prefix), self.assertRaises(gates.AddonsFailure):
                        gates.cubism_rah_diagnostics(root, [])
                log.write_text("clean\n")
                with self.assertRaises(gates.AddonsFailure):
                    gates.cubism_rah_diagnostics(root, [warning])
            log.unlink()
            with self.assertRaises(gates.AddonsFailure):
                gates.cubism_rah_diagnostics(root, [])

    def test_read_containment_checks_bytes_and_parent_listing(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            project = root / "project"
            project.mkdir()
            (project / "input.txt").write_bytes(b"original")
            before, parent = gates.protocol_snapshot(project), gates.cubism_parent_listing(project)
            gates.cubism_unchanged(project, before, parent)
            (project / "input.txt").write_bytes(b"changed")
            with self.assertRaises(gates.AddonsFailure):
                gates.cubism_unchanged(project, before, parent)
            (project / "input.txt").write_bytes(b"original")
            (root / "escaped.txt").write_text("outside")
            with self.assertRaises(gates.AddonsFailure):
                gates.cubism_unchanged(project, before, parent)

    def test_refusals_require_real_protocol_or_tool_error(self):
        gates.cubism_refused({"error": {"code": -32602}}, protocol=True)
        gates.cubism_refused({"result": {"isError": True}})
        for reply in ({}, {"result": {}}, {"result": {"isError": False}}, {"error": {"code": -32603}}):
            for protocol in (False, True):
                with self.subTest(reply=reply, protocol=protocol), self.assertRaises(gates.AddonsFailure):
                    gates.cubism_refused(reply, protocol=protocol)

    def test_overwrite_requires_destination_change_complete_transaction_and_input_preservation(self):
        before = {"baseline.res": "original bytes", "model/source.json": "source"}
        after = {**before, "baseline.res": "imported bytes", "cubism_generated/textures/new.res": "texture"}
        data = {"new_warnings": [], "dependents_checked": [], "transaction": {"id": 1,
                "changed": ["res://baseline.res", "res://cubism_generated/textures/new.res"]}}
        gates.cubism_transaction(data, before, after, "baseline.res")
        for changed in ({**after, "baseline.res": "original bytes"}, {**after, "model/source.json": "modified"}):
            with self.assertRaises(gates.AddonsFailure):
                gates.cubism_transaction(data, before, changed, "baseline.res")

    def test_adversarial_checks_cover_every_tool_and_reject_acceptance(self):
        with tempfile.TemporaryDirectory() as folder:
            project = Path(folder) / "project"
            project.mkdir()
            def respond(_client, _method, params):
                args = params["arguments"]
                malformed = (not isinstance(args, dict) or not args or "extra" in args
                             or not isinstance(args.get("path"), str) or "options" in args
                             or params["name"] == "cubism_import_model" and type(args.get("destination")) is not str)
                return {"error": {"code": -32602}} if malformed else {"result": {"isError": True}}
            with patch.object(gates, "addons_request", side_effect=respond) as request, \
                    patch.object(gates, "addons_call", return_value={"transactions": []}):
                gates.cubism_adversarial(None, project, "res://model/source.model3.json")
                self.assertEqual({call.args[2]["name"] for call in request.call_args_list}, gates.CUBISM_TOOLS)
                arguments = [call.args[2]["arguments"] for call in request.call_args_list]
                self.assertIn(None, arguments)
                self.assertTrue(any(isinstance(args, dict) and args.get("options") == {"rendering/mask_quality": 1.5}
                                    for args in arguments))
            with patch.object(gates, "addons_request", return_value={"result": {}}), \
                    patch.object(gates, "addons_call", return_value={"transactions": []}), self.assertRaises(gates.AddonsFailure):
                gates.cubism_adversarial(None, project, "res://model/source.model3.json")

    def test_failed_import_requires_unchanged_project_and_transaction_history(self):
        with tempfile.TemporaryDirectory() as folder:
            project = Path(folder) / "project"
            project.mkdir()
            with patch.object(gates, "addons_request", return_value={"result": {"isError": True}}), \
                    patch.object(gates, "addons_call", return_value={"transactions": []}):
                gates.cubism_failed_import(None, project)
            with patch.object(gates, "addons_request", return_value={"result": {"isError": True}}), \
                    patch.object(gates, "addons_call", side_effect=[{"transactions": []}, {"transactions": [{"id": 1}]}]), \
                    self.assertRaises(gates.AddonsFailure):
                gates.cubism_failed_import(None, project)

    def test_lifecycle_requires_notifications_revocation_and_fresh_enable(self):
        def call(_client, name, args=None, **kwargs):
            self.assertTrue(kwargs.get("changed") or name == "addons_list")
            return {"value": []} if name == "addons_list" else {"enabled": args.get("enabled"), "saved": True}
        with patch.object(gates, "addons_call", side_effect=call), \
                patch.object(gates, "addons_listing", side_effect=[{}, {}, descriptors()]), \
                patch.object(gates, "addons_request", return_value={"error": {"code": -32602}}) as request:
            gates.cubism_lifecycle(None)
            self.assertEqual(request.call_count, 4)
        with patch.object(gates, "addons_call", side_effect=call), \
                patch.object(gates, "addons_listing", return_value=descriptors()), self.assertRaises(gates.AddonsFailure):
            gates.cubism_lifecycle(None)

    def test_missing_inputs_are_failed_not_skipped_or_passed(self):
        cfg = SimpleNamespace(work=Path("unused"), get=lambda *args: "")
        with patch.dict(os.environ, {}, clear=True), patch.object(gates, "record") as record:
            gates.gate_cubism(cfg, Path("unused"))
        self.assertFalse(record.call_args.args[1])
        self.assertIn("not run: inputs missing", record.call_args.args[2])

    def test_inputs_require_library_identity_and_one_model(self):
        with tempfile.TemporaryDirectory() as folder, patch.dict(os.environ, {}, clear=True):
            root = Path(folder)
            addon, model = root / "addon", root / "model"
            (addon / "bin").mkdir(parents=True)
            model.mkdir()
            cfg = SimpleNamespace(get=lambda section, key, default: str(addon if key == "addon" else model))
            self.assertIsNone(gates.cubism_inputs(cfg))
            (addon / "bin/libgd_cubism.windows.debug.x86_64.dll").write_bytes(b"test placeholder")
            for name in ("plugin.cfg", "gd_cubism.gdextension", "rah_plugin.gd", "rah_tools.cfg"):
                (addon / name).write_text("test placeholder")
            for name in ("res", "editor"):
                (addon / name).mkdir()
            (model / "model.model3.json").write_text("{}")
            self.assertEqual(gates.cubism_inputs(cfg), (addon, model))
            (model / "other.model3.json").write_text("{}")
            self.assertIsNone(gates.cubism_inputs(cfg))
            with patch.dict(os.environ, {"RAH_CUBISM_ADDON": str(root / "missing"), "RAH_CUBISM_MODEL": str(model)}):
                self.assertIsNone(gates.cubism_inputs(cfg))

    def test_inputs_default_to_standard_compat_addon(self):
        with tempfile.TemporaryDirectory() as folder, patch.dict(os.environ, {}, clear=True):
            root = Path(folder)
            addon, model = root / "compat/cubism/addon/gd_cubism", root / "model"
            (addon / "bin").mkdir(parents=True)
            model.mkdir()
            (model / "model.model3.json").write_text("{}")
            (addon / "bin/libgd_cubism.windows.debug.x86_64.dll").write_bytes(b"test placeholder")
            for name in ("plugin.cfg", "gd_cubism.gdextension", "rah_plugin.gd", "rah_tools.cfg"):
                (addon / name).write_text("test placeholder")
            for name in ("res", "editor"):
                (addon / name).mkdir()
            cfg = SimpleNamespace(work=root, get=lambda section, key, default: str(model) if key == "model" else "")
            self.assertEqual(gates.cubism_inputs(cfg), (addon, model))
            with patch.dict(os.environ, {"RAH_CUBISM_ADDON": str(root / "missing")}):
                self.assertIsNone(gates.cubism_inputs(cfg))

    def test_correct_schemas(self):
        gates.cubism_schemas(descriptors())

    def test_schema_mutations_fail(self):
        def option(tools):
            return tools["cubism_import_model"]["inputSchema"]["properties"]["options"]
        mutations = [
            lambda t: t.pop("cubism_inspect_source"),
            lambda t: t["cubism_import_model"]["annotations"].update(readOnlyHint=False),
            lambda t: t["cubism_inspect_resource"]["annotations"].clear(),
            lambda t: t["cubism_validate_export"]["inputSchema"].update(additionalProperties=True),
            lambda t: t["cubism_import_model"]["inputSchema"].update(required=["path"]),
            lambda t: t["cubism_inspect_source"]["inputSchema"]["properties"]["path"].update(type="integer"),
            lambda t: option(t).update(additionalProperties=True),
            lambda t: option(t)["properties"].pop("expressions/import"),
            lambda t: option(t)["properties"]["rendering/mask_quality"].update(enum=[0, 1, 2, 3]),
            lambda t: option(t)["properties"]["motions/convert_to_redot_animation"].update(enum=[False, True]),
            lambda t: option(t)["properties"]["expressions/import"].update(default="true"),
            lambda t: t["cubism_import_model"]["_meta"].update({"rah/requires": ["dependency:SDK"]}),
            lambda t: t["cubism_inspect_source"]["_meta"].update({"rah/contexts": ["gpu"]}),
        ]
        for mutation in mutations:
            tools = copy.deepcopy(descriptors())
            mutation(tools)
            with self.subTest(mutation=mutations.index(mutation)), self.assertRaises(gates.AddonsFailure):
                gates.cubism_schemas(tools)

    def test_transaction_requires_complete_sidecars_and_unchanged_inputs(self):
        before = {"model/model.model3.json": "source"}
        after = {**before, "agent-model.res": "model", "cubism_generated/textures/generated.res": "texture"}
        data = {"new_warnings": [], "dependents_checked": [], "transaction": {"id": 1,
                "changed": ["res://agent-model.res", "res://cubism_generated/textures/generated.res"]}}
        gates.cubism_transaction(data, before, after)
        for changed_data, changed_after in (
            ({**data, "transaction": None}, after),
            ({**data, "transaction": {"id": 1, "changed": ["res://agent-model.res"]}}, after),
            (data, {**after, "model/model.model3.json": "modified"}),
            ({**data, "warnings": ["unexpected"]}, after),
            ({**data, "new_warnings": ["unexpected"]}, after),
        ):
            with self.subTest(data=changed_data), self.assertRaises(gates.AddonsFailure):
                gates.cubism_transaction(changed_data, before, changed_after)
        missing_sidecar = {**before, "agent-model.res": "model"}
        missing_data = {**data, "transaction": {"id": 1, "changed": ["res://agent-model.res"]}}
        with self.assertRaises(gates.AddonsFailure):
            gates.cubism_transaction(missing_data, before, missing_sidecar)

    def test_stock_uses_cubism_marker_and_strict_pre_marker_rule(self):
        marker = "Cubism gate editor quit"
        with tempfile.TemporaryDirectory() as folder:
            project = Path(folder)
            for output, passed in ((marker + "\n", True), ("WARNING: unexpected\n" + marker, False),
                                   ("", False), (marker + "\nERROR: unexpected", False)):
                with patch.object(gates, "run_bounded", return_value=(0, output)) as run:
                    problems = gates.cubism_stock_phase("editor", project, {}, True, [])
                self.assertEqual(not problems, passed)
                cmd = run.call_args.args[0]
                self.assertIn("--headless", cmd)
                self.assertIn("Dummy", cmd)
                self.assertGreaterEqual(int(cmd[cmd.index("--quit-after") + 1]), 2)
                self.assertNotIn("-d", cmd)

    def test_stock_crash_requires_clean_fresh_copy_retry(self):
        cfg = SimpleNamespace(work=Path("work"))
        marker = "Cubism gate editor quit\n"
        with tempfile.TemporaryDirectory() as folder:
            tmp = Path(folder)
            with patch.object(gates, "cubism_project", return_value="res://model/model.model3.json") as prepare, \
                    patch.object(gates, "run_bounded", side_effect=[(0xc0000005, marker), (0, marker),
                                 (0, "Cubism gate game quit\n")]):
                project, _ = gates.cubism_stock(cfg, tmp, (tmp, tmp))
            self.assertEqual(project.name, "cubism-project-1")
            self.assertEqual(prepare.call_count, 2)
            self.assertNotEqual(prepare.call_args_list[0].args[0], prepare.call_args_list[1].args[0])
            with patch.object(gates, "cubism_project", return_value="res://model/model.model3.json") as prepare, \
                    patch.object(gates, "run_bounded", return_value=(0, "WARNING: unexpected\n" + marker)):
                with self.assertRaises(gates.AddonsFailure):
                    gates.cubism_stock(cfg, tmp, (tmp, tmp))
            self.assertEqual(prepare.call_count, 1)


if __name__ == "__main__":
    unittest.main()
