"""Compatibility specification, input and offline-policy regression tests."""

import copy
import json
import os
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_compat as compat
import rah_gates as gates


class CompatTests(unittest.TestCase):
    def test_pilots_have_four_active_levels_and_no_payload(self):
        for identifier in ("cubism", "joystick"):
            spec = compat.load_spec(identifier)
            self.assertEqual(set(compat.LEVELS) & spec.keys(), set(compat.LEVELS))
            self.assertTrue(all("deferred" not in spec[level] for level in compat.LEVELS))

    def test_voxel_is_an_unmodified_extension_with_an_overlay(self):
        spec = compat.load_spec("voxel")
        self.assertEqual(spec["group"], "zylann_voxel")
        self.assertFalse(spec["_plugin_enabled"])
        self.assertTrue(all("deferred" not in spec[level] for level in compat.LEVELS))
        self.assertNotIn("rah_tools.cfg", spec["inputs"]["addon"]["files"])
        self.assertNotIn("plugin.cfg", spec["inputs"]["addon"]["files"])
        self.assertTrue(spec["tools"]["overlay"]["inventory"])
        self.assertTrue(spec["game"]["prints"])

    def test_resource_address_readbacks_compare_the_saved_resource(self):
        operations = compat.load_spec("voxel")["data"]["operations"]
        for i, operation in enumerate(operations):
            if operation["tool"] != "node_set_property":
                continue
            pair = copy.deepcopy(operations[i:i + 2])
            compat.validate_data_calls(pair)
            for field, value in (("path", "res://wrong.tres"), ("type", "Object")):
                changed = copy.deepcopy(pair)
                changed[1]["expect"]["value"][field] = value
                with self.subTest(field=field), self.assertRaises(compat.CompatFailure):
                    compat.validate_data_calls(changed)

    def test_ids_cannot_escape_spec_root(self):
        for identifier in ("../cubism", "", "a/b", "invalid:id", "a\\b"):
            with self.subTest(identifier=identifier), self.assertRaises(compat.CompatFailure):
                compat.load_spec(identifier)

    def test_invalid_specs_fail_instead_of_skipping_levels(self):
        baseline = compat.load_spec("joystick")
        mutations = [
            lambda s: s.pop("data"),
            lambda s: s.update(addon="../addon"),
            lambda s: s["data"].update(operations=[]),
            lambda s: s["data"].update(files=["../outside.tscn"]),
            lambda s: s["tools"].update(calls=[]),
            lambda s: s["tools"]["calls"][0].pop("expect"),
            lambda s: s["game"].update(deferred="headless failure"),
            lambda s: s["game"].update(deferred="", requires=["gpu"]),
            lambda s: s["loads"].update(deferred="needs GPU", requires=["gpu"]),
            lambda s: s["game"].update(no_runtime_surface=" "),
            lambda s: s["game"].update(no_runtime_surface=1),
            lambda s: s["game"].update(no_runtime_surface="editor only", expect={**s["game"]["expect"], "calls": [{"tool": "x"}]}),
        ]
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "joystick/project").mkdir(parents=True)
            (root / "joystick/project/project.godot").write_text('[editor_plugins]\nenabled=PackedStringArray("res://addons/cuedot-joystick/plugin.cfg")')
            for mutate in mutations:
                spec = copy.deepcopy(baseline)
                mutate(spec)
                (root / "joystick/spec.json").write_text(json.dumps(spec))
                with self.subTest(mutation=mutations.index(mutate)), self.assertRaises(compat.CompatFailure):
                    compat.load_spec("joystick", root)

    def test_overlay_flow_requires_inventory_transactions_pins_and_handoff(self):
        spec = compat.load_spec("voxel")
        addon = spec["group"]
        names = [c["tool"] for c in spec["tools"]["calls"]]
        rows = [dict(row, signature={"name": row["method"]}, docs="review", side_effects=[])
                for row in spec["tools"]["overlay"]["inventory"]]
        group = {"manifest": "missing", "overlay": "missing"}
        path = "res://rah/addons/" + addon + "/rah_tools.cfg"
        with tempfile.TemporaryDirectory() as folder:
            workspace = Path(folder)
            def respond(_h, _client, operation, _variables):
                tool = operation["tool"]
                if tool == "addons_manifest_draft":
                    return {"inventory": rows, "total": len(rows), "truncated": False}
                if "Refused" in operation["arguments"].get("text", ""):
                    return {"written": False, "accepted": [], "rejected": [{}] * 4}
                target = workspace / path.removeprefix("res://")
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text("pin=one\npin=two\n")
                return {"written": True, "accepted": names, "rejected": [], "path": path}
            h = SimpleNamespace(protocol_snapshot=lambda _: {}, edit_transaction_problems=lambda *a: [],
                                addons_call=lambda *a: {"changes": [{"path": path}]})
            with patch.object(compat, "call", side_effect=respond) as called:
                compat.overlay_manifest(h, None, spec, workspace, group)
                self.assertEqual([c.args[2]["tool"] for c in called.call_args_list],
                                 ["addons_manifest_draft", "addons_manifest_save", "addons_manifest_save", "addons_manifest_pin"])
                rows.pop()
                with self.assertRaisesRegex(compat.CompatFailure, "omitted"):
                    compat.overlay_manifest(h, None, spec, workspace, group)
                rows.append(dict(spec["tools"]["overlay"]["inventory"][-1], signature={"name": "method"}, docs="", side_effects=[]))
                h.edit_transaction_problems = lambda *a: ["bad transaction"]
                with self.assertRaisesRegex(compat.CompatFailure, "transaction"):
                    compat.overlay_manifest(h, None, spec, workspace, group)
                h.edit_transaction_problems = lambda *a: []
                h.addons_call = lambda *a: {"changes": []}
                with self.assertRaisesRegex(compat.CompatFailure, "handoff"):
                    compat.overlay_manifest(h, None, spec, workspace, group)

    def test_scan_limited_tools_are_incomplete(self):
        group = {"id": "demo", "enabled": False, "tools": ["demo_x"]}
        enabled = dict(group, enabled=True, scan_limited=["demo_x"])
        replies = iter([{"value": [group]}, {}, {"value": [enabled]}])
        h = SimpleNamespace(addons_call=lambda *args, **kwargs: next(replies))
        spec = {"group": "demo", "tools": {"calls": [{"tool": "demo_x", "expect": {}}]}}
        with self.assertRaisesRegex(compat.CompatFailure, "scan_limited"):
            compat.editor_tools(h, None, spec, {}, None, None)

    def test_gpu_deferral_and_no_operations_reason_are_explicit(self):
        spec = compat.load_spec("joystick")
        spec.pop("_plugin_enabled")
        spec["game"] = {"deferred": "GPU rendering requires M6c", "requires": ["gpu"]}
        spec["tools"] = {"calls": [], "no_operations_reason": "No agent operations; data only."}
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "joystick/project").mkdir(parents=True)
            (root / "joystick/project/project.godot").write_text('[editor_plugins]\nenabled=PackedStringArray("res://addons/cuedot-joystick/plugin.cfg")')
            (root / "joystick/spec.json").write_text(json.dumps(spec))
            self.assertTrue(compat.load_spec("joystick", root)["_plugin_enabled"])

    def test_inputs_default_to_work_container_and_support_overrides(self):
        spec = compat.load_spec("joystick")
        with tempfile.TemporaryDirectory() as folder:
            work = Path(folder)
            addon = work / "compat/joystick/addon/cuedot-joystick"
            addon.mkdir(parents=True)
            cfg = SimpleNamespace(work=work, get=lambda *args: "")
            self.assertIsNone(compat.inputs(cfg, spec))
            for name in spec["inputs"]["addon"]["files"]:
                (addon / name).write_text("fixture")
            self.assertEqual(compat.inputs(cfg, spec), {"addon": addon})
            cfg.get = lambda section, key, default: str(addon) if key == "joystick.addon" else ""
            self.assertEqual(compat.inputs(cfg, spec), {"addon": addon})

    def test_cubism_legacy_and_compat_override_precedence(self):
        spec = compat.load_spec("cubism")
        with tempfile.TemporaryDirectory() as folder, patch.dict(os.environ, {}, clear=True):
            work = Path(folder)
            addon, model = work / "payload", work / "model"
            model.mkdir()
            for name in spec["inputs"]["addon"]["files"]:
                p = addon / name
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text("fixture")
            for name in spec["inputs"]["addon"]["directories"]:
                (addon / name).mkdir(exist_ok=True)
            (model / "one.model3.json").write_text("{}")
            values = {("cubism", "addon"): str(addon), ("cubism", "model"): str(model)}
            cfg = SimpleNamespace(work=work, get=lambda section, key, default: values.get((section, key), default))
            self.assertEqual(compat.inputs(cfg, spec), {"addon": addon, "model": model})
            with patch.dict(os.environ, {"RAH_CUBISM_ADDON": str(work / "missing")}):
                self.assertIsNone(compat.inputs(cfg, spec))
                values["compat", "cubism.addon"] = str(addon)
                self.assertIsNotNone(compat.inputs(cfg, spec))
            (model / "two.model3.json").write_text("{}")
            self.assertIsNone(compat.inputs(cfg, spec))

    def test_missing_inputs_fail_with_required_message(self):
        cfg = SimpleNamespace(work=Path("unused"), get=lambda *args: "")
        with patch.object(gates, "record") as record:
            compat.run(gates, cfg, Path("unused"), "joystick")
        self.assertEqual(record.call_args.args[:2], ("compat:joystick", False))
        self.assertEqual(record.call_args.args[2], "not run: inputs missing")

    def test_all_specs_and_alias_dispatch(self):
        complete = ["loads", "data", "tools", "adapters", "game"]
        with patch.object(compat, "run_one", return_value=([], complete)) as run, patch.object(gates, "record") as record:
            compat.run(gates, None, None)
            specs = sorted(p.parent.name for p in compat.ROOT.glob("*/spec.json"))
            self.assertGreaterEqual(len(specs), 2)
            self.assertEqual(run.call_count, len(specs))
            self.assertEqual({c.args[0] for c in record.call_args_list}, {"compat:" + s for s in specs})
        with patch.object(compat, "run_one", return_value=([], complete)), patch.object(gates, "record") as record:
            gates.gate_cubism(None, None)
            self.assertEqual(record.call_args.args[:2], ("cubism", True))
            self.assertIn("adapters", record.call_args.args[2])
        # The four levels alone are not complete: the adapters stage must have run too.
        with patch.object(compat, "run_one", return_value=([], list(compat.LEVELS))), patch.object(gates, "record") as record:
            compat.run(gates, None, None, "joystick")
            self.assertFalse(record.call_args.args[1])
            self.assertIn("incomplete", record.call_args.args[2])

    def test_summary_tells_replayed_adapter_recordings_from_declared_reasons(self):
        complete = ["loads", "data", "tools", "adapters", "game"]
        for identifier, expected, absent in (("kick", "adapters (1 verified)", "adapters: none"),
                                             ("joystick", "adapters: none", "verified")):
            with self.subTest(identifier=identifier), patch.object(compat, "run_one", return_value=([], complete)), \
                    patch.object(gates, "record") as record:
                compat.run(gates, None, None, identifier)
            self.assertTrue(record.call_args.args[1])
            detail = record.call_args.args[2]
            self.assertIn(expected, detail)
            self.assertNotIn(absent, detail)
            self.assertTrue(detail.startswith("loads, data, tools, adapters"))
            self.assertIn("game pass (offline)", detail)

    def test_incomplete_levels_do_not_pass(self):
        with patch.object(compat, "run_one", return_value=([], ["loads", "data", "tools", "game deferred (GPU): later"])), patch.object(gates, "record") as record:
            compat.run(gates, None, None, "joystick")
        self.assertFalse(record.call_args.args[1])
        self.assertIn("incomplete", record.call_args.args[2])

    def test_invalid_gate_name_is_fixed_and_record_scrubs_names(self):
        with patch.object(gates, "record") as record:
            private = "X:" + "\\private\\file"
            compat.run(gates, None, None, private)
        self.assertEqual(record.call_args.args[0], "compat:<invalid>")
        with patch("builtins.print") as output:
            gates.record(private, False, "failure")
        self.assertNotIn("private", str(output.call_args))
        gates.results.pop()

    def test_data_requires_tier_zero_and_readback_of_each_value(self):
        operations = compat.load_spec("joystick")["data"]["operations"]
        compat.validate_data_calls(operations)
        for changed in (operations[:1], [{"tool": "addon_call", "expect": {"value": 1}}],
                        [operations[2], {**operations[3], "expect": {"value": 17}}]):
            with self.subTest(changed=changed), self.assertRaises(compat.CompatFailure):
                compat.validate_data_calls(changed)

    def test_empty_input_and_missing_or_disabled_addon_are_rejected(self):
        baseline = compat.load_spec("joystick")
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            project = root / "joystick/project"
            project.mkdir(parents=True)
            config = project / "project.godot"
            config.write_text('[editor_plugins]\nenabled=PackedStringArray("res://addons/cuedot-joystick/plugin.cfg")')
            specfile = root / "joystick/spec.json"
            for change in (lambda s: s["inputs"]["addon"].update(files=[]),
                           lambda s: s["inputs"]["addon"].update(files=["plugin.gd"])):
                spec = copy.deepcopy(baseline)
                change(spec)
                specfile.write_text(json.dumps(spec))
                with self.assertRaises(compat.CompatFailure):
                    compat.load_spec("joystick", root)
            specfile.write_text(json.dumps(baseline))
            config.write_text("config_version=5")
            with self.assertRaises(compat.CompatFailure):
                compat.load_spec("joystick", root)

    def test_game_prints_match_lines_across_debugger_batches_in_order(self):
        expected = ["mesh valid", "terrain valid", "quit"]
        compat.check_prints({"log": ["engine banner\n", "mesh valid\nterrain valid", "quit"]}, expected)
        for log in ([], ["terrain valid", "mesh valid", "quit"], ["mesh valid", "quit"],
                    ["prefix mesh valid", "terrain valid", "quit"]):
            with self.subTest(log=log), self.assertRaises(compat.CompatFailure):
                compat.check_prints({"log": log}, expected)

    def test_subset_preserves_types_array_lengths_and_nested_values(self):
        self.assertTrue(compat.subset({"a": {"value": 2, "extra": True}}, {"a": {"value": 2}}))
        for actual, expected in ((True, 1), (1, 1.0), ({}, {"x": 1}), ([1, 2], [1]), ([1], [2])):
            self.assertFalse(compat.subset(actual, expected))

    def test_placeholders_are_exact_values_not_arbitrary_text_substitution(self):
        self.assertEqual(compat.expand({"x": ["$model", "prefix $model"]}, {"$model": "res://model/source.json"}),
                         {"x": ["res://model/source.json", "prefix $model"]})

    def test_stock_only_retries_unknown_and_uses_fresh_project_and_userdata(self):
        spec = compat.load_spec("joystick")
        cfg = SimpleNamespace(work=Path("work"))
        def phase(_h, _exe, _project, _env, _spec, _editor, notes):
            if not notes:
                notes.append("unknown")
                return ["stock access violation"]
            return []
        with patch.object(compat, "prepare", return_value={}) as prepare, patch.object(compat, "phase", side_effect=phase), patch.object(gates, "isolated_env", return_value={}) as env:
            project, _ = compat.stock_project(gates, cfg, Path("trials"), spec, {})
            self.assertEqual(project.name, "stock-project-1")
            self.assertEqual(prepare.call_count, 2)
            self.assertNotEqual(prepare.call_args_list[0].args[3], prepare.call_args_list[1].args[3])
            self.assertNotEqual(env.call_args_list[0].args, env.call_args_list[1].args)
        with patch.object(compat, "prepare", return_value={}) as prepare, patch.object(compat, "phase", return_value=["warning"]), patch.object(gates, "isolated_env", return_value={}):
            with self.assertRaises(compat.CompatFailure):
                compat.stock_project(gates, cfg, Path("trials"), spec, {})
            self.assertEqual(prepare.call_count, 1)

    def test_phase_has_strict_marker_diagnostics_and_bounded_dummy_audio(self):
        spec = compat.load_spec("joystick")
        marker = spec["loads"]["editor_marker"]
        for output, passed in ((marker, True), ("WARNING: unexpected\n" + marker, False), ("", False)):
            with patch.object(gates, "run_bounded", return_value=(0, output)) as run:
                self.assertEqual(not compat.phase(gates, "engine", Path("project"), {}, spec, True, []), passed)
                cmd = run.call_args.args[0]
                self.assertIn("Dummy", cmd)
                self.assertNotIn("-d", cmd)
                self.assertGreaterEqual(int(cmd[cmd.index("--quit-after") + 1]), 2)
                self.assertLessEqual(run.call_args.args[3], 120)

    def test_call_checks_expected_refusals_results_and_diagnostics(self):
        success = {"result": {"structuredContent": {"value": {"ok": True}}}}
        entry = {"tool": "demo_query", "expect": {"value": {"ok": True}}}
        with patch.object(gates, "addons_request", return_value=success):
            compat.call(gates, None, entry, {})
            with self.assertRaises(compat.CompatFailure):
                compat.call(gates, None, {**entry, "expect": {"value": {"ok": False}}}, {})
        denied = {"result": {"isError": True, "structuredContent": {"details": {"code": "denied"}}}}
        with patch.object(gates, "addons_request", return_value=denied):
            compat.call(gates, None, {"tool": "demo_network", "error": "denied"}, {})
            with self.assertRaises(compat.CompatFailure):
                compat.call(gates, None, entry, {})
        with patch.object(gates, "addons_request", return_value={"result": {"structuredContent": {"warnings": ["unexpected"]}}}):
            with self.assertRaises(compat.CompatFailure):
                compat.call(gates, None, {"tool": "demo_query"}, {})

    def test_tools_require_complete_coverage_pins_and_actual_declared_denial(self):
        spec = {"group": "demo", "tools": {"calls": [{"tool": "demo_net", "error": "denied", "requires": ["network"]}]}}
        group = {"id": "demo", "tools": ["demo_net"], "enabled": False}
        descriptor = {"_meta": {"rah/requires": ["network"]}}
        def replies(row):
            visible = row["enabled"]
            def respond(_client, name, *args, **kwargs):
                nonlocal visible
                if name == "addons_enable":
                    visible = True
                    return {}
                # A manifest-only group has no generated names until enable.
                return {"value": [{**row, "enabled": visible, "tools": row["tools"] if visible else []}]}
            return respond
        with patch.object(gates, "addons_call", side_effect=replies(group)), patch.object(gates, "addons_listing", return_value={"demo_net": descriptor}), patch.object(compat, "call") as call:
            compat.editor_tools(gates, None, spec, {}, None, None)
            self.assertEqual(call.call_count, 1)
        mutations = [
            ({**group, "tools": ["demo_net", "demo_missing"]}, descriptor, spec),
            ({**group, "stale": ["demo_net"]}, descriptor, spec),
            ({**group, "unpinned": ["demo_net"]}, descriptor, spec),
            ({**group, "rejected": ["demo_net"]}, descriptor, spec),
            ({**group, "enabled": True}, descriptor, spec),
            (group, {"_meta": {"rah/requires": []}}, spec),
            (group, descriptor, {"group": "demo", "tools": {"calls": [{"tool": "demo_net", "expect": {"ok": True}}]}}),
        ]
        for row, tool, changed_spec in mutations:
            with self.subTest(group=row, descriptor=tool), patch.object(gates, "addons_call", side_effect=replies(row)), patch.object(gates, "addons_listing", return_value={"demo_net": tool}), self.assertRaises(compat.CompatFailure):
                compat.editor_tools(gates, None, changed_spec, {}, None, None)

    def test_no_operations_checks_consistent_group_after_lazy_enable(self):
        spec = {"group": "demo", "tools": {"calls": [], "no_operations_reason": "Data-only plugin"}}
        hidden = {"id": "demo", "tools": [], "enabled": False}
        enabled = {**hidden, "enabled": True}
        replies = [{"value": [hidden]}, {}, {"value": [enabled]}, {"value": [enabled]}]
        with patch.object(gates, "addons_call", side_effect=replies) as call:
            compat.editor_tools(gates, None, spec, {}, None, None)
            self.assertEqual([c.args[1] for c in call.call_args_list], ["addons_list", "addons_enable", "addons_list", "addons_list"])
        with patch.object(gates, "addons_call", side_effect=replies[:-1] + [{"value": []}]), self.assertRaises(compat.CompatFailure):
            compat.editor_tools(gates, None, spec, {}, None, None)


# Local paths for refusal tests, built from parts so this file never spells one out.
LEAK = "C:" + "\\Us" + "ers\\name\\project"
LEAKS = (LEAK + "\\tree.tres", "D:" + "/work/tree.tres", "\\\\server\\share\\tree.tres", "//server/share/tree.tres",
         "/ho" + "me/name/tree.tres", "Us" + "ers/name/tree.tres")


class AdapterSpecTests(unittest.TestCase):
    """Static validation of the adapters block and of tests/compat/<id>/adapters/*.json."""

    def copy(self, identifier, folder):
        """A loadable copy of a shipped spec and its recordings; never the add-on."""
        spec = compat.load_spec(identifier)
        recordings = {"adapters/" + r["op"] + ".json": copy.deepcopy(r) for r in spec.pop("_adapters")}
        spec.pop("_plugin_enabled")
        root = Path(folder)
        (root / identifier / "project").mkdir(parents=True)
        source = (compat.ROOT / identifier / "project/project.godot").read_text(encoding="utf-8")
        (root / identifier / "project/project.godot").write_text(source, encoding="utf-8")
        self.write(root, identifier, spec, recordings)
        return root, spec, recordings

    def write(self, root, identifier, spec, recordings):
        (root / identifier / "spec.json").write_text(json.dumps(spec), encoding="utf-8")
        for name, recording in recordings.items():
            target = root / identifier / name
            target.parent.mkdir(exist_ok=True)
            target.write_text(json.dumps(recording), encoding="utf-8")

    def test_every_spec_declares_recordings_or_a_reason(self):
        specs = sorted(p.parent.name for p in compat.ROOT.glob("*/spec.json"))
        self.assertEqual(len(specs), 14)
        recorded = set()
        for identifier in specs:
            spec = compat.load_spec(identifier)
            block = spec["adapters"]
            self.assertNotEqual("recordings" in block, "no_recordings_reason" in block, identifier)
            if "recordings" in block:
                recorded.add(identifier)
                self.assertEqual([r["op"] for r in spec["_adapters"]],
                                 [Path(name).stem for name in block["recordings"]])
            else:
                self.assertEqual(spec["_adapters"], [])
                self.assertTrue(block["not_recordable"], identifier)
        self.assertEqual(recorded, {"cubism", "kick", "limbo", "orchestrator", "rumble", "youtube", "twitcher"})

    def test_shipped_recordings_are_text_without_payload_or_local_paths(self):
        files = [p for p in compat.ROOT.glob("*/adapters/**/*") if p.is_file()]
        self.assertTrue(files)
        for path in files:
            with self.subTest(path=path.relative_to(compat.ROOT).as_posix()):
                self.assertEqual(path.suffix, ".json")
                raw = path.read_bytes()
                self.assertNotIn(b"\0", raw)
                text = raw.decode("ascii")
                recording = json.loads(text)
                self.assertEqual((recording["format"], recording["api"]), ("rah.compat.adapter", 1))
                self.assertNotIn("base64", text)
                self.assertNotIn("blob", text)
                self.assertFalse(compat.has_local_path(recording))
                self.assertFalse(gates.protocol_has_path(recording))
                self.assertFalse(set(recording.get("requires", [])) & (compat.DENY | {"external_process"}))
                if recording["mode"] == "golden":
                    self.assertTrue(recording["expect"])
                else:
                    self.assertTrue(recording["binding"])

    def test_cubism_model_is_a_placeholder_and_export_is_not_recordable(self):
        spec = compat.load_spec("cubism")
        recording = next(r for r in spec["_adapters"] if r["op"] == "import_model")
        self.assertEqual(recording["samples"][0]["args"]["source"], "$model")
        self.assertEqual(recording["binding"], "cubism_import_model")
        self.assertIn({"control": "Project > Tools > Validate and Export Cubism (confirmation and output-folder dialog triggers Python export check)",
                       "reason": "external_process"}, spec["adapters"]["not_recordable"])

    def test_missing_or_invalid_adapters_block_fails(self):
        mutations = [
            lambda s: s.pop("adapters"),
            lambda s: s.update(adapters=[]),
            lambda s: s["adapters"].update(no_recordings_reason=""),
            lambda s: s["adapters"].update(no_recordings_reason="  \n"),
            lambda s: s["adapters"].update(no_recordings_reason=1),
            lambda s: s["adapters"].pop("no_recordings_reason"),
            lambda s: s["adapters"].update(recordings=[]),
            lambda s: s["adapters"].update(recordings=["adapters/setup_dialog.json"]),
            lambda s: s["adapters"].update(extra=True),
            lambda s: s["adapters"].update(not_recordable=[{"control": "Docs button", "reason": "boring"}]),
            lambda s: s["adapters"].update(not_recordable=[{"control": "", "reason": "person"}]),
            lambda s: s["adapters"].update(not_recordable=[{"control": "Docs button"}]),
            lambda s: s["adapters"].update(not_recordable=[{"control": LEAK, "reason": "person"}]),
            # A recordings entry that is not a string is a spec failure, never a TypeError.
            lambda s: (s["adapters"].pop("no_recordings_reason"), s["adapters"].update(recordings=[{"op": "x"}])),
            lambda s: (s["adapters"].pop("no_recordings_reason"), s["adapters"].update(recordings=[["adapters/x.json"]])),
            lambda s: (s["adapters"].pop("no_recordings_reason"), s["adapters"].update(recordings=[1, None])),
            lambda s: (s["adapters"].pop("no_recordings_reason"), s["adapters"].update(recordings="adapters/x.json")),
        ]
        with tempfile.TemporaryDirectory() as folder:
            root, baseline, _ = self.copy("joystick", folder)
            self.assertEqual(compat.load_spec("joystick", root)["_adapters"], [])
            for mutate in mutations:
                spec = copy.deepcopy(baseline)
                mutate(spec)
                self.write(root, "joystick", spec, {})
                with self.subTest(mutation=mutations.index(mutate)), self.assertRaises(compat.CompatFailure):
                    compat.load_spec("joystick", root)
        with tempfile.TemporaryDirectory() as folder:
            root, baseline, _ = self.copy("joystick", folder)
            for mutate, message in ((mutations[0], "adapters block missing"), (mutations[2], "must not be blank"),
                                    (mutations[3], "must not be blank"), (mutations[9], "not_recordable")):
                spec = copy.deepcopy(baseline)
                mutate(spec)
                self.write(root, "joystick", spec, {})
                with self.subTest(message=message), self.assertRaisesRegex(compat.CompatFailure, message):
                    compat.load_spec("joystick", root)

    def test_recordings_and_reason_together_fail(self):
        with tempfile.TemporaryDirectory() as folder:
            root, spec, recordings = self.copy("kick", folder)
            self.assertEqual(len(compat.load_spec("kick", root)["_adapters"]), 1)
            spec["adapters"]["no_recordings_reason"] = "Nothing to record."
            self.write(root, "kick", spec, recordings)
            with self.assertRaisesRegex(compat.CompatFailure, "exactly one"):
                compat.load_spec("kick", root)

    def test_adapters_folder_holds_only_declared_json_recordings(self):
        with tempfile.TemporaryDirectory() as folder:
            root, spec, recordings = self.copy("kick", folder)
            adapters = root / "kick/adapters"
            for name, content in (("payload.dll", b"MZ\0\0"), ("plugin.gd", b"extends EditorPlugin\n"),
                                  ("notes.txt", b"text"), ("extra.json", b"{}"), ("model.moc3", b"MOC3")):
                (adapters / name).write_bytes(content)
                with self.subTest(name=name), self.assertRaisesRegex(compat.CompatFailure, "adapters folder"):
                    compat.load_spec("kick", root)
                (adapters / name).unlink()
            (adapters / "blobs").mkdir()
            with self.assertRaisesRegex(compat.CompatFailure, "adapters folder"):
                compat.load_spec("kick", root)
            (adapters / "blobs").rmdir()
            (adapters / "setup_dialog.json").write_text("not json", encoding="utf-8")
            with self.assertRaisesRegex(compat.CompatFailure, "missing or invalid"):
                compat.load_spec("kick", root)
            (adapters / "setup_dialog.json").unlink()
            with self.assertRaisesRegex(compat.CompatFailure, "adapters folder"):
                compat.load_spec("kick", root)
        # A spec without recordings may not hide files in an adapters folder either.
        with tempfile.TemporaryDirectory() as folder:
            root, spec, _ = self.copy("joystick", folder)
            (root / "joystick/adapters").mkdir()
            (root / "joystick/adapters/addon.zip").write_bytes(b"PK")
            with self.assertRaisesRegex(compat.CompatFailure, "adapters folder"):
                compat.load_spec("joystick", root)

    def test_invalid_recordings_fail(self):
        mutations = [
            lambda r: r.update(format="rah.adapter.recording"),
            lambda r: r.update(api=2),
            lambda r: r.update(api=1.0),
            lambda r: r.update(group="youtube"),
            lambda r: r.update(op="other"),
            lambda r: r.update(mode="replay"),
            lambda r: r.update(unknown=True),
            lambda r: r.update(steps=[]),
            lambda r: r["steps"][0].update(control=r["steps"][0].pop("target")),
            lambda r: r["steps"][0].update(type=r["steps"][0].pop("action")),
            lambda r: r["steps"][0].update(action="click"),
            lambda r: r["steps"][0]["target"].update(node="Button"),
            lambda r: r["steps"][0]["target"].pop("class"),
            lambda r: r["steps"][0]["target"].update(root="$undeclared"),
            lambda r: r["steps"][0]["target"].update(path="@arg:path"),
            lambda r: r["steps"].append({"action": "wait", "target": r["steps"][0]["target"]}),
            lambda r: r["steps"].append({"action": "set", "target": r["steps"][0]["target"]}),
            lambda r: r["dialogs"][0].update(answer="ok"),
            lambda r: r["dialogs"][0].pop("class"),
            lambda r: r["steps"].append({"action": "wait", "until": "ready"}),
            lambda r: r["steps"].append({"action": "wait", "until": 1}),
            lambda r: r["steps"].append({"action": "wait", "kind": "idle"}),
            lambda r: r["steps"][0].update(kind="press"),
            lambda r: r["steps"][0].update(action=["press"]),
            lambda r: r["steps"][0].update(action={"action": "press"}),
            lambda r: r.update(mode=["golden"]),
            lambda r: r.update(context=["data"]),
            lambda r: r.update(arg_kinds={"path": "file"}),
            lambda r: r.update(arg_kinds={"path": 1}),
            lambda r: r.update(arg_kinds=["res_path"]),
            lambda r: r.update(inputs={"path": {"type": "string"}}, arg_kinds={"other": "plain"}),
            lambda r: r.update(compare={"res://*.tres": "fuzzy"}),
            lambda r: r.update(compare={"res://*.tres": ["bytes"]}),
            lambda r: r.update(compare=["bytes"]),
            lambda r: r["dialogs"][0].update(owner="person"),
            lambda r: r["dialogs"][0].update(owner=["addon"]),
            lambda r: r["dialogs"][0].update(owner={"owner": "addon"}),
            lambda r: r["dialogs"][0].update(owner="stock_picker"),
            lambda r: r["dialogs"][0].update(fields=[{"path": "../Escape", "value": 1}]),
            lambda r: r["dialogs"][0].update(fields=[{"path": "Box/../../Escape", "value": 1}]),
            lambda r: r["dialogs"][0].update(fields=[{"path": "/root/Escape", "value": 1}]),
            lambda r: r["dialogs"][0].update(fields=[{"path": "Box\\Escape", "value": 1}]),
            lambda r: r["dialogs"][0].update(fields=[{"path": "Box:text", "value": 1}]),
            lambda r: r["dialogs"][0].update(fields=[{"path": "Box/@arg:x", "value": 1}]),
            lambda r: r["dialogs"][0].update(fields=[{"path": "Box/Field"}]),
            lambda r: r["dialogs"][0].update(fields=[{"path": "Box/Field", "value": 1, "extra": 2}]),
            lambda r: r["dialogs"][0].update(fields=[{"path": "", "value": 1}]),
            lambda r: r["dialogs"][0].update(fields=[{"value": 1}]),
            lambda r: r["dialogs"][0].update(fields={"path": "Field"}),
            lambda r: r["dialogs"].append({"class": "EditorFileDialog", "owner": "stock_picker", "fields": [{"path": "Box/File", "value": "sub/file.txt"}]}),
            lambda r: r["dialogs"].append({"class": "FileDialog", "owner": "stock_picker", "fields": [{"path": "Box/File", "value": "res://../escape.txt"}]}),
            lambda r: r["dialogs"].append({"class": "EditorFileDialog", "owner": "stock_picker", "fields": [{"path": "Box/File", "value": ""}]}),
            lambda r: r.update(editor_state={"tabs": []}),
            lambda r: r.update(samples=[]),
            lambda r: r.update(samples=[{"name": "default"}, {"name": "default"}]),
            lambda r: r["samples"][0].update(fixtures=[{"path": "res://model.moc3", "base64": "TU9DMw=="}]),
            lambda r: r["samples"][0].update(fixtures=[{"path": "res://../outside.txt", "text": "x"}]),
            lambda r: r["samples"][0].update(fixtures=[{"path": "user://outside.txt", "text": "x"}]),
            lambda r: r.pop("expect"),
            lambda r: r.update(expect={}),
            lambda r: r.update(expect={"anything": True}),
            lambda r: r.update(binding="kick_validate_config"),
            lambda r: r.update(route="method"),
            lambda r: r.update(timeout_s=601),
            lambda r: r.update(isolation="none"),
            lambda r: r.update(context="live"),
            lambda r: r.update(requires=["telepathy"]),
            lambda r: r.update(roots={"editor": {"kind": "main", "class": "Editor"}}),
            lambda r: r.update(roots={"$editor": {"kind": "window", "class": "Editor"}}),
        ]
        with tempfile.TemporaryDirectory() as folder:
            root, spec, recordings = self.copy("kick", folder)
            (name, baseline), = recordings.items()
            for mutate in mutations:
                recording = copy.deepcopy(baseline)
                mutate(recording)
                self.write(root, "kick", spec, {name: recording})
                with self.subTest(mutation=mutations.index(mutate)), self.assertRaises(compat.CompatFailure):
                    compat.load_spec("kick", root)
            self.write(root, "kick", spec, {name: baseline})
            compat.load_spec("kick", root)

    def test_valid_native_recording_fields_load(self):
        with tempfile.TemporaryDirectory() as folder:
            root, spec, recordings = self.copy("kick", folder)
            (name, baseline), = recordings.items()
            recording = copy.deepcopy(baseline)
            recording["steps"].append({"action": "wait", "until": "idle"})
            recording["steps"].append({"action": "wait", "frames": 3})
            kinds = sorted(compat.ARG_KIND_VALUES)
            recording["inputs"] = {kind: {"type": "string"} for kind in kinds}
            recording["arg_kinds"] = {kind: kind for kind in kinds}
            recording["compare"] = {"res://" + mode + "/*": mode for mode in sorted(compat.COMPARE_MODE_VALUES)}
            recording["dialogs"][0].update(owner="addon", fields=[{"path": "Box/Field", "value": "x"}])
            recording["dialogs"].append({
                "class": "EditorFileDialog",
                "owner": "stock_picker",
                "fields": [
                    {"path": "VBox/Name", "value": "picked.txt"},
                    {"path": "VBox/Path", "value": "res://picked.txt"},
                    {"path": "VBox/Arg", "value": "@arg:res_path"},
                ],
            })
            self.write(root, "kick", spec, {name: recording})
            self.assertEqual(len(compat.load_spec("kick", root)["_adapters"]), 1)

    def test_requires_may_not_name_a_denied_capability_or_a_child_process(self):
        with tempfile.TemporaryDirectory() as folder:
            root, spec, recordings = self.copy("kick", folder)
            (name, baseline), = recordings.items()
            for requirement in sorted(compat.DENY | {"external_process"}):
                recording = copy.deepcopy(baseline)
                recording["requires"] = [requirement]
                self.write(root, "kick", spec, {name: recording})
                with self.subTest(requirement=requirement), self.assertRaisesRegex(compat.CompatFailure, "denied capability"):
                    compat.load_spec("kick", root)
            recording = copy.deepcopy(baseline)
            recording["requires"] = ["restart"]
            self.write(root, "kick", spec, {name: recording})
            compat.load_spec("kick", root)

    def test_differential_recording_must_bind_a_covered_tool(self):
        with tempfile.TemporaryDirectory() as folder:
            root, spec, recordings = self.copy("limbo", folder)
            (name, baseline), = recordings.items()
            self.assertEqual(compat.adapter_binding(baseline), "limbo_create_tree")
            for binding in ("limbo_unknown_tool", "manifest:unknown_tool", "scene_read", "orchestrator_create", "manifest:"):
                recording = copy.deepcopy(baseline)
                recording["binding"] = binding
                self.write(root, "limbo", spec, {name: recording})
                with self.subTest(binding=binding), self.assertRaisesRegex(compat.CompatFailure, "covered in tools.calls"):
                    compat.load_spec("limbo", root)
            for binding in ("", None):
                recording = copy.deepcopy(baseline)
                recording["binding"] = binding
                self.write(root, "limbo", spec, {name: recording})
                with self.subTest(binding=binding), self.assertRaisesRegex(compat.CompatFailure, "needs a binding"):
                    compat.load_spec("limbo", root)
            recording = copy.deepcopy(baseline)
            recording.pop("binding")
            self.write(root, "limbo", spec, {name: recording})
            with self.assertRaisesRegex(compat.CompatFailure, "needs a binding"):
                compat.load_spec("limbo", root)
            # manifest:<key> names the add-on's own manifest tool.
            recording = copy.deepcopy(baseline)
            recording["binding"] = "manifest:create_tree"
            self.write(root, "limbo", spec, {name: recording})
            loaded = compat.load_spec("limbo", root)["_adapters"][0]
            self.assertEqual(compat.adapter_binding(loaded), "limbo_create_tree")
            # A tool that is only checked for refusal is not covered.
            changed = copy.deepcopy(spec)
            changed["tools"]["calls"] = [c for c in changed["tools"]["calls"]
                                         if c["tool"] != "limbo_create_tree" or "error" in c]
            self.write(root, "limbo", changed, {name: baseline})
            with self.assertRaises(compat.CompatFailure):
                compat.load_spec("limbo", root)

    def test_local_paths_in_a_recording_fail(self):
        places = (lambda r, v: r["samples"][0]["args"].update(path=v),
                  lambda r, v: r["dialogs"][0].update(path=v),
                  lambda r, v: r.update(description="Saves to " + v),
                  lambda r, v: r.update(compare={v: "ignore"}))
        with tempfile.TemporaryDirectory() as folder:
            root, spec, recordings = self.copy("limbo", folder)
            (name, baseline), = recordings.items()
            for value in LEAKS:
                for place in places:
                    recording = copy.deepcopy(baseline)
                    place(recording, value)
                    self.write(root, "limbo", spec, {name: recording})
                    with self.subTest(value=value, place=places.index(place)), \
                            self.assertRaisesRegex(compat.CompatFailure, "local path"):
                        compat.load_spec("limbo", root)
        for value in ("res://adapter_tree.tres", "uid://abc", "@arg:path", "analytics:read:extensions",
                      "https://example.invalid/docs"):
            self.assertFalse(compat.has_local_path({"value": [value]}), value)

    def test_golden_subset_treats_empty_expectations_as_exact(self):
        outcome = {"files": {"added": [], "changed": [], "deleted": []}, "history": {}, "idempotent": True,
                   "dialogs_seen": [{"class": "AcceptDialog", "title": "Setup", "handler": 0, "buttons": ["Close"]}]}
        self.assertTrue(compat.golden_subset(outcome, {"history": {}, "files": {"added": []}}))
        self.assertTrue(compat.golden_subset(outcome, {"dialogs_seen": [{"class": "AcceptDialog", "handler": 0}]}))
        for expected in ({"history": {"global": {"added": ["Set x"]}}}, {"dialogs_seen": []}, {"idempotent": 1},
                         {"files": {"added": [{"path": "res://x"}]}}):
            self.assertFalse(compat.golden_subset(outcome, expected))
        self.assertFalse(compat.golden_subset({"history": {"global": {"added": ["Set x"]}}}, {"history": {}}))


class AdapterStageTests(unittest.TestCase):
    """The adapters stage against a scripted sandbox: draft, then record, save and verify."""

    MODEL = "res://model/sample.model3.json"

    def setUp(self):
        holder = tempfile.TemporaryDirectory()
        self.addCleanup(holder.cleanup)
        self.workspace = Path(holder.name)
        self.requests = []
        self.record_error = None
        self.record_changes = {}
        self.stored_changes = {}
        self.verify_states = {}
        self.verify_error = None
        self.verify_changes = {}
        self.running = 0
        self.draft_pages = None

    def controls(self, spec):
        """What addons_adapter_draft would list for the shipped recordings."""
        roots = [{"id": "tool_menu", "kind": "tool_menu", "class": "PopupMenu"}]
        controls = []
        for recording in spec["_adapters"]:
            for row in recording.get("roots", {}).values():
                roots.append({"id": row["kind"] + ":@" + row["class"] + "@4242", "kind": row["kind"], "class": row["class"]})
            for step in recording["steps"]:
                target = step.get("target")
                if target is None or target["root"] in recording.get("lazy_roots", []):
                    continue
                locator = dict(target, path=target.get("path", "Panel#0/Bar#0/" + target["class"] + "#3"))
                if locator["root"].startswith("$"):
                    row = recording["roots"][locator["root"]]
                    locator["root"] = row["kind"] + ":@" + row["class"] + "@4242"
                controls.append({"locator": locator, "drive": step["action"], "visible": False})
        return roots, controls

    def outcome(self, recording):
        """The outcome the replay would store for a recording that behaves as expected."""
        outcome = {"files": {"added": [], "changed": [], "deleted": []}, "history": {}, "settings": [],
                   "log": {"errors": [], "warnings": []}, "dialogs_seen": [], "undo_check": "n/a", "idempotent": True}
        for key, value in recording.get("expect", {}).items():
            outcome[key] = copy.deepcopy(value)
        outcome["log"].setdefault("warnings", [])
        for row in outcome["dialogs_seen"]:
            row.update(text="", buttons=["OK"], fields=[])
        for row in outcome["history"].values():
            row.update(count=len(row["added"]), unsaved=True)
        return outcome

    def respond(self, spec):
        by_op = {r["op"]: r for r in spec["_adapters"]}
        group = spec["group"]
        roots, controls = self.controls(spec)
        staged = {}
        self.saved = set()

        def structured(value):
            return {"result": {"structuredContent": value}}

        def refused(details):
            return {"result": {"isError": True, "structuredContent": {"details": details}}}

        def request(_client, _method, params=None, **_kwargs):
            name, args = params["name"], params["arguments"]
            self.requests.append((name, copy.deepcopy(args)))
            if name == "addons_adapter_draft":
                if self.draft_pages is not None:
                    return structured(self.draft_pages.pop(0))
                rows = controls[args["offset"]:args["offset"] + args["limit"]]
                return structured({"addon": group, "roots": roots, "controls": rows, "total": len(controls),
                                   "truncated": args["offset"] + len(rows) < len(controls), "refused": []})
            if name in ("addons_adapter_record", "addons_adapter_verify"):
                self.pending = (name, args)
                self.polls = self.running
                return structured({"job": "job-" + str(len(self.requests))})
            if name == "job_status":
                self.polls -= 1
                return structured({"job": args["job"], "state": "running" if self.polls >= 0 else "done"})
            if name == "job_result":
                tool, started = self.pending
                if tool == "addons_adapter_record":
                    if self.record_error is not None:
                        return refused(self.record_error)
                    recording = by_op[started["op"]]
                    differential = recording["mode"] == "differential"
                    names = [sample["name"] for sample in started["samples"]]
                    staging = "stg-" + format(len(staged) + 1, "08x")
                    staged[staging] = (recording, started)
                    result = {"staging": staging, "addon": group, "op": started["op"],
                              "route": "method" if differential else "button", "equivalent": differential,
                              "comparisons": [{"sample": n, "equivalent": True, "differences": []} for n in names]
                              if differential else [],
                              "requires": [], "annotations": {}, "samples": [{"sample": n, "ok": True} for n in names]}
                    result.update(copy.deepcopy(self.record_changes))
                    return structured(result)
                if self.verify_error is not None:
                    return refused(self.verify_error)
                ops = [{"op": op, "state": self.verify_states.get(op, "verified")} for op in sorted(self.saved)]
                return structured(dict({"addon": group, "ops": ops, "replay": "done"}, **self.verify_changes))
            if name == "addons_adapter_save":
                recording, started = staged[args["staging"]]
                for sample in started["samples"]:
                    stored = {"format": "rah.adapter.recording", "op": started["op"], "sample": sample["name"],
                              "args": sample.get("args", {}), "outcome": self.outcome(recording),
                              "side_effects": {"process": {"started": 0, "active_delta": 0, "images": []}}}
                    for key, value in self.stored_changes.items():
                        stored[key].update(copy.deepcopy(value))
                    target = self.workspace / "rah/adapters" / group / started["op"] / (sample["name"] + ".json")
                    target.parent.mkdir(parents=True, exist_ok=True)
                    target.write_text(json.dumps(stored), encoding="utf-8")
                self.saved.add(started["op"])
                return structured({"written": True, "target": "project", "op": started["op"], "shadowed": False,
                                   "route": "method" if "binding" in started else "button",
                                   "new_warnings": [], "dependents_checked": [], "transaction": {"id": 1, "changed": []}})
            raise AssertionError("unexpected tool " + name)

        return request

    def run_stage(self, identifier, variables=None):
        spec = compat.load_spec(identifier)
        with patch.object(gates, "addons_request", side_effect=self.respond(spec)), \
                patch.object(gates, "protocol_snapshot", return_value={}), \
                patch.object(gates, "edit_transaction_problems", return_value=[]) as transaction, \
                patch.object(compat.time, "sleep") as sleep:
            try:
                compat.adapters_stage(gates, None, spec, variables or {}, self.workspace)
            finally:
                self.sleeps = sleep.call_count
                self.transactions = transaction.call_count
        return spec

    def tools(self):
        return [name for name, _ in self.requests if not name.startswith("job_")]

    def arguments(self, tool):
        return [args for name, args in self.requests if name == tool]

    def test_no_recordings_reason_runs_nothing(self):
        for identifier in ("joystick", "git", "p2p", "rapier", "spout", "steam", "voxel"):
            self.run_stage(identifier)
        self.assertEqual(self.requests, [])
        # Any use of the sandbox would raise AttributeError here.
        compat.adapters_stage(SimpleNamespace(), None, compat.load_spec("joystick"), {}, Path("unused"))

    def test_golden_recording_is_drafted_recorded_saved_and_verified(self):
        self.running = 2
        spec = self.run_stage("kick")
        self.assertEqual(self.tools(), ["addons_adapter_draft", "addons_adapter_record", "addons_adapter_save",
                                        "addons_adapter_verify"])
        self.assertEqual([name for name, _ in self.requests if name.startswith("job_")],
                         (["job_status"] * 3 + ["job_result"]) * 2)
        self.assertEqual((self.sleeps, self.transactions), (4, 1))
        record, = self.arguments("addons_adapter_record")
        recording, = spec["_adapters"]
        self.assertEqual((record["addon"], record["op"]), ("kick", "setup_dialog"))
        self.assertEqual(record["steps"], [{"action": "menu", "target": {
            "root": "tool_menu", "path": "Cuedot Kick Setup", "class": "PopupMenu", "text": "Cuedot Kick Setup"}}])
        self.assertEqual(record["dialogs"], recording["dialogs"])
        self.assertEqual(record["declared_requires"], [])
        self.assertIs(record["declared_read_only"], True)
        # Compat-only keys never reach the tool: its mode is the replay editor's data or gpu mode.
        self.assertFalse({"mode", "expect", "format", "api", "group", "requires", "roots", "route"} & record.keys())
        self.assertEqual(self.arguments("addons_adapter_save"), [{"addon": "kick", "staging": "stg-00000001"}])
        self.assertEqual(self.arguments("addons_adapter_verify"), [{"addon": "kick"}])

    def test_every_shipped_recording_passes_the_scripted_sandbox(self):
        for identifier in ("cubism", "kick", "limbo", "orchestrator", "rumble", "youtube", "twitcher"):
            self.requests.clear()
            with self.subTest(identifier=identifier):
                spec = self.run_stage(identifier, {"$model": self.MODEL})
                count = len(spec["_adapters"])
                self.assertEqual(self.tools(), ["addons_adapter_draft"]
                                 + ["addons_adapter_record", "addons_adapter_save"] * count + ["addons_adapter_verify"])

    def test_differential_recording_binds_the_tool_and_resolves_roots_from_the_draft(self):
        spec = self.run_stage("limbo")
        record, = self.arguments("addons_adapter_record")
        self.assertEqual(record["binding"], "limbo_create_tree")
        self.assertEqual(record["method_args"], {"path": "@arg:path"})
        self.assertEqual((record["isolation"], record["editor_state"]), ("restart", {"main_screen": "LimboAI"}))
        self.assertEqual([step["target"]["root"] for step in record["steps"]], ["main:@LimboAIEditor@4242"] * 2)
        self.assertEqual([step["target"]["text"] for step in record["steps"]], ["New", "Save"])
        # The repository's recording keeps its alias; the generated node name exists in memory only.
        self.assertEqual({step["target"]["root"] for step in spec["_adapters"][0]["steps"]}, {"$editor"})

    def test_a_missing_path_is_found_in_the_draft_by_class_and_text(self):
        self.run_stage("orchestrator")
        record, = self.arguments("addons_adapter_record")
        self.assertEqual(record["steps"], [{"action": "menu", "item": "About Redot Node Scripting", "target": {
            "root": "main:@OrchestratorWindowWrapper@4242", "path": "Panel#0/Bar#0/MenuButton#3",
            "class": "MenuButton", "text": "Help"}}])

    def test_lazy_inspector_roots_pass_through_and_fixtures_are_text(self):
        self.run_stage("twitcher")
        record, = self.arguments("addons_adapter_record")
        # The live draft names a _parse_property editor by its parent: a container root, not an inspector one.
        self.assertEqual(record["steps"][0]["target"]["root"], "container:VBoxContainer")
        self.assertEqual(record["editor_state"], {"edit": {"resource": "res://adapter_scopes.tres"}})
        fixture, = record["samples"][0]["fixtures"]
        self.assertEqual(set(fixture), {"path", "text"})

    def test_model_placeholder_is_filled_in_memory_only(self):
        before = (compat.ROOT / "cubism/adapters/import_model.json").read_bytes()
        spec = self.run_stage("cubism", {"$model": self.MODEL})
        record = next(args for args in self.arguments("addons_adapter_record") if args["op"] == "import_model")
        self.assertEqual(record["samples"], [{"name": "default", "args": {
            "source": self.MODEL, "destination": "res://adapter-import.res"}}])
        self.assertEqual(record["dialogs"][0]["path"], "@arg:source")
        self.assertEqual(record["compare"], {"*.res": "exists"})
        loaded = next(r for r in spec["_adapters"] if r["op"] == "import_model")
        self.assertEqual(loaded["samples"][0]["args"]["source"], "$model")
        self.assertEqual((compat.ROOT / "cubism/adapters/import_model.json").read_bytes(), before)
        self.assertNotIn(b"sample.model3", before)

    def test_record_failures_stop_before_save(self):
        for code in ("unknown_dialog", "ui_changed", "native_dialog", "denied_observed", "timeout"):
            self.requests.clear()
            self.record_error = {"code": "record_failed", "samples": [{"sample": "default", "ok": False, "error": {
                "message": "server text that must not reach the report", "details": {"code": code, "class": "AcceptDialog"}}}]}
            with self.subTest(code=code), \
                    self.assertRaisesRegex(compat.CompatFailure, "^adapter setup_dialog record: " + code + "$"):
                self.run_stage("kick")
            self.assertEqual(self.tools(), ["addons_adapter_draft", "addons_adapter_record"])
        self.record_error = {"code": "replay_failed", "replay": "error"}
        with self.assertRaisesRegex(compat.CompatFailure, "^adapter setup_dialog record: replay_failed$"):
            self.run_stage("kick")
        self.record_error = {"code": "Not A Code"}
        with self.assertRaisesRegex(compat.CompatFailure, "^adapter setup_dialog record: failed$"):
            self.run_stage("kick")

    def test_undeclared_process_or_outside_write_fails(self):
        for measured in (["external_process"], ["external_side_effects"], ["network"], ["restart"]):
            self.requests.clear()
            self.record_changes = {"requires": measured}
            with self.subTest(measured=measured), self.assertRaisesRegex(compat.CompatFailure, "undeclared requirement"):
                self.run_stage("kick")
            self.assertNotIn("addons_adapter_save", self.tools())
        self.requests.clear()
        self.record_changes = {}
        self.stored_changes = {"side_effects": {"process": {"started": 1}}}
        with self.assertRaisesRegex(compat.CompatFailure, "external process"):
            self.run_stage("kick")
        self.assertNotIn("addons_adapter_verify", self.tools())

    def test_golden_outcome_must_match_the_expectation(self):
        changes = [
            {"files": {"added": [{"path": "res://kick.cfg", "raw": "00"}], "changed": [], "deleted": []}},
            {"history": {"global": {"added": ["Set kick"], "count": 1, "unsaved": True}}},
            {"settings": [{"name": "kick/enabled"}]},
            {"log": {"errors": ["ERROR: setup failed"], "warnings": []}},
            {"dialogs_seen": []},
            {"dialogs_seen": [{"class": "AcceptDialog", "title": "Another Setup", "handler": 0}]},
            {"idempotent": False},
        ]
        for outcome in changes:
            self.requests.clear()
            self.stored_changes = {"outcome": outcome}
            with self.subTest(outcome=outcome), self.assertRaisesRegex(compat.CompatFailure, "golden expectation"):
                self.run_stage("kick")
            self.assertNotIn("addons_adapter_verify", self.tools())

    def test_differential_route_and_equivalence_are_checked(self):
        self.record_changes = {"route": "button", "equivalent": False}
        with self.assertRaisesRegex(compat.CompatFailure, "route differs"):
            self.run_stage("limbo")
        self.record_changes = {"comparisons": [{"sample": "default", "equivalent": False, "differences": [
            {"kind": "editor_history", "expected": {}, "actual": {"global": ["Save"]}}]}]}
        with self.assertRaisesRegex(compat.CompatFailure, "button and method differ"):
            self.run_stage("limbo")
        self.record_changes = {"comparisons": []}
        with self.assertRaisesRegex(compat.CompatFailure, "comparisons missing"):
            self.run_stage("limbo")
        self.record_changes = {"samples": [{"sample": "default", "ok": False}]}
        with self.assertRaisesRegex(compat.CompatFailure, "samples differ"):
            self.run_stage("limbo")
        # A golden button may not silently become a method route either.
        self.record_changes = {"route": "method"}
        with self.assertRaisesRegex(compat.CompatFailure, "route differs"):
            self.run_stage("kick")
        self.assertNotIn("addons_adapter_save", self.tools())

    def test_every_recorded_op_must_reach_verified(self):
        for state in ("mismatch", "ui_changed", "unknown_dialog", "unverified", "hung", "error"):
            self.requests.clear()
            self.verify_states = {"validate_models": state}
            with self.subTest(state=state), \
                    self.assertRaisesRegex(compat.CompatFailure, "^adapter validate_models verify: " + state + "$"):
                self.run_stage("cubism", {"$model": self.MODEL})
            self.assertEqual(self.tools()[-1], "addons_adapter_verify")
        self.verify_states = {}
        self.verify_error = {"code": "replay_timeout"}
        with self.assertRaisesRegex(compat.CompatFailure, "^adapter verify: replay_timeout$"):
            self.run_stage("kick")
        self.verify_error = None
        self.verify_changes = {"ops": []}
        with self.assertRaisesRegex(compat.CompatFailure, "^adapter setup_dialog verify: missing$"):
            self.run_stage("kick")
        self.verify_changes = {"replay": "cancelled"}
        with self.assertRaisesRegex(compat.CompatFailure, "replay did not finish"):
            self.run_stage("kick")

    def test_draft_must_be_complete_unambiguous_and_hold_every_control(self):
        spec = compat.load_spec("orchestrator")
        roots, controls = self.controls(spec)
        page = {"addon": "orchestrator", "roots": roots, "controls": controls, "total": len(controls), "truncated": False}
        cases = [
            (dict(page, controls=[], total=0), "control missing or ambiguous"),
            (dict(page, controls=controls * 2, total=2 * len(controls)), "control missing or ambiguous"),
            (dict(page, roots=roots[:1]), "root missing or ambiguous"),
            (dict(page, roots=roots + roots[1:]), "root missing or ambiguous"),
            (dict(page, refused=[{"path": "Help", "class": "MenuButton", "code": "ambiguous_owner"}]), "refused or truncated"),
            (dict(page, inventory_truncated=True), "refused or truncated"),
            (dict(page, total=len(controls) + 1), "incomplete"),
            (dict(page, controls=None), "page invalid"),
            (dict(page, addon="another"), "result differs"),
        ]
        for reply, message in cases:
            self.requests.clear()
            self.draft_pages = [reply]
            with self.subTest(message=message), self.assertRaisesRegex(compat.CompatFailure, message):
                self.run_stage("orchestrator")
            self.assertEqual(self.tools(), ["addons_adapter_draft"])
        # Pages are followed to the end.
        self.requests.clear()
        filler = [{"locator": {"root": "tool_menu", "path": "Other " + str(i), "class": "PopupMenu", "text": "Other"}}
                  for i in range(3)]
        self.draft_pages = [dict(page, controls=filler[:2], total=4, truncated=True),
                            dict(page, controls=filler[2:] + controls, total=4, truncated=False)]
        self.run_stage("orchestrator")
        self.assertEqual([args["offset"] for args in self.arguments("addons_adapter_draft")], [0, 2])

    def test_replies_and_saved_recordings_with_local_paths_fail(self):
        self.record_changes = {"note": LEAKS[1]}
        with self.assertRaisesRegex(compat.CompatFailure, "local path"):
            self.run_stage("kick")
        self.record_changes = {}
        self.stored_changes = {"outcome": {"log": {"errors": ["ERROR: " + LEAK], "warnings": []}}}
        with self.assertRaisesRegex(compat.CompatFailure, "local path"):
            self.run_stage("kick")

    def test_a_job_that_never_ends_hits_the_deadline(self):
        self.running = 10 ** 6
        clock = iter(range(0, 10 ** 7, 400))
        with patch.object(compat.time, "monotonic", side_effect=lambda: next(clock)), \
                self.assertRaisesRegex(compat.CompatFailure, "job deadline exceeded"):
            self.run_stage("kick")
        self.assertEqual(self.tools(), ["addons_adapter_draft", "addons_adapter_record"])


class AdapterRunTests(unittest.TestCase):
    """run_one places the adapters stage between the tools and game levels of one session."""

    def run_spec(self, identifier, stage=None, inputs=True):
        self.started = []
        spec = compat.load_spec(identifier)
        holder = tempfile.TemporaryDirectory()
        self.addCleanup(holder.cleanup)
        tmp = Path(holder.name)
        workspace, project = tmp / "workspace", tmp / "project"
        order, counter = [], [0]
        variables = {"$model": "res://model/m.model3.json"}

        class Failure(Exception):
            pass

        def snapshot(path):
            if Path(path) == workspace:
                counter[0] += 1
                return {name: str(counter[0]) for name in spec["data"]["files"]}
            return {}

        def addons_call(_client, name, *_args, **_kwargs):
            if name == "host_info":
                return {"ready": True, "project": {"path": str(workspace)}}
            return {"changes": [{"path": "res://" + name} for name in spec["data"]["files"]]}

        client = SimpleNamespace(close=lambda: order.append("close") or 0, stderr="")
        h = SimpleNamespace(AddonsFailure=Failure, protocol_snapshot=snapshot, addons_call=addons_call,
                            start_client=lambda *a, **k: self.started.append(k) or client, initialize=lambda c: {"result": {}},
                            edit_transaction_problems=lambda *a: [], cubism_rah_diagnostics=lambda *a: None)

        def call(_h, _client, entry, _variables):
            order.append(entry["tool"])
            if entry["tool"] == "game_run":
                return {"exit_code": 0, "errors": [], "warnings": [], "log": spec["game"].get("prints", []),
                        "game_tools": [c["tool"] for c in spec["game"].get("expect", {}).get("calls", [])]}
            return {}

        def adapters(*args):
            order.append("adapters_stage")
            self.stage_args = args
            if stage is not None:
                raise stage
        with patch.object(compat, "inputs", return_value={"addon": tmp} if inputs else None), \
                patch.object(compat, "stock_project", return_value=(project, variables)), \
                patch.object(compat, "call", side_effect=call), patch.object(compat, "dump", return_value={}), \
                patch.object(compat, "editor_tools", side_effect=lambda *a: order.append("editor_tools")), \
                patch.object(compat, "adapters_stage", side_effect=adapters):
            problems, completed = compat.run_one(h, SimpleNamespace(), tmp, spec)
        return spec, problems, completed, order, workspace, variables

    def test_adapters_run_after_tools_and_before_the_game(self):
        for identifier in ("joystick", "kick"):
            spec, problems, completed, order, workspace, variables = self.run_spec(identifier)
            with self.subTest(identifier=identifier):
                self.assertEqual(problems, [])
                self.assertEqual(completed, ["loads", "data", "tools", "adapters", "game"])
                tail = [step for step in order if step in ("editor_tools", "adapters_stage", "game_run", "close")]
                self.assertEqual(tail, ["editor_tools", "adapters_stage", "game_run", "close"])
                self.assertEqual(self.stage_args[2:], (spec, variables, workspace))

    def test_session_denies_the_four_capabilities_and_recordings_may_not_need_a_child_process(self):
        # Core game_run launches its instrumented child, so the session itself cannot deny external_process.
        self.assertNotIn("external_process", compat.DENY)
        self.assertEqual(compat.NO_RECORDING, compat.DENY | {"external_process"})
        self.run_spec("kick")
        deny, = [k["deny"] for k in self.started]
        self.assertEqual(set(deny.split(",")), {"network", "person", "external_side_effects", "secrets"})

    def test_a_failing_recording_fails_the_spec_and_names_the_stage(self):
        failure = compat.CompatFailure("adapter setup_dialog record: unknown_dialog")
        _, problems, completed, order, _, _ = self.run_spec("kick", stage=failure)
        self.assertEqual(problems, ["adapters: adapter setup_dialog record: unknown_dialog"])
        self.assertEqual(completed, ["loads", "data", "tools"])
        self.assertNotIn("game_run", order)
        self.assertEqual(order[-1], "close")
        with patch.object(compat, "run_one", return_value=(problems, completed)), patch.object(gates, "record") as record:
            compat.run(gates, None, None, "kick")
        self.assertEqual(record.call_args.args[:2], ("compat:kick", False))
        self.assertEqual(record.call_args.args[2], "adapters: adapter setup_dialog record: unknown_dialog")

    def test_missing_inputs_still_report_not_run_before_any_stage(self):
        _, problems, completed, order, _, _ = self.run_spec("kick", inputs=False)
        self.assertEqual((problems, completed, order), (["not run: inputs missing"], [], []))


if __name__ == "__main__":
    unittest.main()
