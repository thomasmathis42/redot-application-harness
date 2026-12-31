"""Adversarial add-on gate checks without launching an editor."""
import copy
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_gates as gates


def success(data):
    return {"result": {"structuredContent": data}}


def refusal(code, text=""):
    return {"result": {"isError": True, "structuredContent": {"details": {"code": code}, "message": text}}}


def status(state="running", progress=0.25):
    return {"job": "one", "tool": "rah_demo_slow", "state": state, "progress": progress,
            "message": "working", "started": 1, "finished": None if state == "running" else 2}


class Client:
    def __init__(self, messages=()):
        self.messages = list(messages)
        self.sent = []

    def send(self, method, params):
        self.sent.append((method, params))
        return 1

    def wait_for(self, predicate, timeout):
        while self.messages:
            message = self.messages.pop(0)
            if predicate(message):
                return message
        return None


class Sandbox:
    """Small correct fixture model; mutations exercise the actual gate orchestration."""
    def __init__(self, root, defect=None, deny=False):
        self.root = root
        self.workspace = root / "workspace"
        self.workspace.mkdir()
        (self.workspace / "project.godot").write_text("fixture")
        self.defect, self.deny = defect, deny
        self.enabled = self.generated = False
        self.history = []
        self.jobs = {}
        self.current = None
        self.closed = False
        self.reloaded = False
        self.reload_id = None

    def group(self):
        generated = gates.ADDON_GENERATED if self.generated and self.defect != "generated missing" else set()
        return {"id": "rah_demo", "enabled": self.enabled,
                "tools": sorted(gates.ADDON_MANUAL | generated), "generated": sorted(generated)}

    def listing(self):
        core = {name: {"name": name} for name in ("host_info", "addons_enable", "addons_disable",
                "addons_list", "job_status", "job_result", "job_cancel", "job_list", "transaction_list", "game_run", "rah_test_write")}
        if (self.enabled or self.defect == "initial visible"
                or (self.defect == "disabled visible" and self.generated)):
            core.update({name: {"name": name} for name in gates.ADDON_MANUAL | gates.ADDON_GENERATED})
            for name, args, doc in (("rah_demo_add", {"a": "integer", "b": "integer"}, "Adds two integers."),
                                   ("rah_demo_total", {}, "Returns the sum of the stored integers."),
                                   ("rah_demo_setting", {"name": "string", "default_value": None}, "Setting documentation.")):
                core[name].update({"inputSchema": {"type": "object", "additionalProperties": False,
                                  "properties": {key: {"type": kind} for key, kind in args.items()},
                                  "required": list(args)}, "description": doc})
            setting = core["rah_demo_setting"]
            setting["inputSchema"]["required"] = ["name"]
            setting["inputSchema"]["properties"]["default_value"] = {"additionalProperties": True, "default": None}
            if self.defect == "setting required":
                setting["inputSchema"]["required"].append("default_value")
            if self.defect == "setting typed":
                setting["inputSchema"]["properties"]["default_value"]["type"] = "string"
            if self.defect == "setting default":
                setting["inputSchema"]["properties"]["default_value"]["default"] = "wrong"
            if self.defect == "setting docs":
                setting["description"] = "Generic method."
            if self.reloaded:
                core["rah_demo_add"]["description"] = "Reloaded add description."
            if self.defect == "generated docs":
                core["rah_demo_add"]["description"] = "generic"
            if self.defect == "generated schema":
                core["rah_demo_add"]["inputSchema"]["properties"]["a"]["type"] = "string"
            if self.defect == "prefix listed":
                core["other_name"] = {"name": "other_name"}
        if self.defect == "jobs missing" or (self.defect == "jobs initially hidden" and not self.enabled):
            for name in ("job_status", "job_result", "job_cancel", "job_list"):
                core.pop(name, None)
        if self.defect == "generated missing":
            for name in gates.ADDON_GENERATED:
                core.pop(name, None)
        if self.defect == "core hidden" and self.enabled:
            core.pop("host_info", None)
        return core

    def write(self, tool):
        (self.workspace / "demo_out.txt").write_bytes(b"RAH demo\n")
        tid = len(self.history) + 1
        transaction = {"id": tid, "changed": ["res://demo_out.txt"]}
        self.history.insert(0, {"id": tid, "tool": tool})
        return {"path": "res://demo_out.txt", "transaction": transaction,
                "new_warnings": [], "dependents_checked": []}

    def call(self, client, name, args=None, *, error=None, mentions=None, changed=False):
        args = args or {}
        if error:
            if name == "rah_demo_write":
                if self.defect == "no write lock":
                    return gates.addons_reply(success({}), error)
                self.jobs[self.current]["lock_seen"] = True
            reply = refusal(error, "addons_enable network")
            if self.defect == "hidden callable" and error == "not_enabled":
                reply = success({})
            if self.defect == "deny ignored" and error == "denied":
                reply = success({})
            return gates.addons_reply(reply, error, mentions)
        if name == "host_info":
            return {"ready": True, "project": {"path": str(self.workspace)},
                    "addons": [self.group()], "denied": [] if self.defect == "deny missing" else
                    (["network"] if self.deny else [])}
        if name == "addons_list":
            group = self.group()
            if self.defect == "group state":
                group["enabled"] = not self.enabled
            if self.defect == "group tools":
                group["tools"] = []
            if self.defect == "group generated" and self.generated:
                group["generated"] = []
            return {"value": [group]}
        if name in ("addons_enable", "addons_disable"):
            if self.defect == "no notification":
                raise gates.AddonsFailure("list_changed missing")
            self.enabled = name == "addons_enable"
            self.generated = True
            return {}
        if name == "log_read":
            return {"lines": [] if self.defect == "prefix log" else [
                {"error": True, "text": "other_name must start with rah_demo_"}]}
        if name == "rah_demo_echo":
            return {} if self.defect == "echo" else args
        if name == "rah_demo_net":
            return {}
        if name == "transaction_list":
            return {"transactions": copy.deepcopy(self.history)}
        if name == "transaction_revert":
            if args["id"] == self.reload_id:
                (self.workspace / "addons/rah_demo/rah_tools.cfg").unlink()
                (self.workspace / "addons/rah_demo").rmdir()
                (self.workspace / "addons").rmdir()
                self.reloaded = self.defect == "reload restore"
                return {}
            (self.workspace / "demo_out.txt").unlink()
            self.history.insert(0, {"id": len(self.history) + 1, "tool": "transaction_revert"})
            if self.defect == "revert" or (self.defect == "write job revert" and self.current is not None):
                (self.workspace / "extra").write_text("wrong")
            return {}
        if name == "rah_demo_write":
            if self.current is not None and self.defect == "lock retained":
                raise gates.AddonsFailure("tool call failed")
            data = self.write(name)
            if self.defect == "write bytes":
                (self.workspace / "demo_out.txt").write_bytes(b"wrong")
            if self.defect == "transaction missing":
                data["transaction"] = None
            if self.defect == "transaction history":
                self.history[0]["tool"] = "external"
            return data
        if name == "rah_test_write":
            target = self.workspace / "addons/rah_demo/rah_tools.cfg"
            target.parent.mkdir(parents=True)
            target.write_text(args["text"])
            self.reloaded = self.defect != "reload unchanged"
            self.reload_id = len(self.history) + 1
            self.history.insert(0, {"id": self.reload_id, "tool": name})
            return {"transaction": {"id": self.reload_id}}
        if name in ("rah_demo_slow", "rah_demo_slow_write"):
            job = str(len(self.jobs) + 1)
            self.jobs[job] = {"poll": 0, "cancel": False, "tool": name, "lock_seen": False}
            self.current = job
            return {"job": job}
        if name == "job_cancel":
            self.jobs[args["job"]]["cancel"] = True
            return {}
        if name == "job_status":
            job = self.jobs[args["job"]]
            job["poll"] += 1
            running = job["poll"] == 1 or (job["tool"] == "rah_demo_slow_write" and job["poll"] == 2)
            if self.defect == "no progress":
                running = False
            state = "running" if running else ("cancelled" if job["cancel"] else "done")
            if self.defect == "cancel ignored" and state == "cancelled":
                state = "done"
            result = {**status(state, 0.25 if running else 1), "job": args["job"], "tool": job["tool"]}
            return result
        if name == "job_result":
            job = self.jobs[args["job"]]
            if job["tool"] == "rah_demo_slow_write":
                data = self.write(job["tool"])
                if self.defect == "write job transaction":
                    data["transaction"]["changed"] = []
                return data
            return {"done": self.defect != "job result"}
        if name == "rah_demo_add":
            return {"value": 0 if self.defect == "generated result" else args["a"] + args["b"]}
        if name == "rah_demo_total":
            return {"value": 0 if self.defect == "generated total" else 7}
        if name == "class_docs":
            assert args == {"class": "ProjectSettings", "members": ["get_setting"]}
            return {"source": "doc_data", "methods": [] if self.defect == "engine docs" else
                    [{"name": "get_setting", "description": "Setting documentation."}]}
        if name == "rah_demo_setting":
            if self.defect == "setting result":
                return {"value": "wrong"}
            return {"value": "RAH Add-on API Fixture" if args["name"] == "application/config/name" else
                    (None if self.defect == "setting fallback" else args.get("default_value"))}
        if name == "game_run":
            data = {"exit_code": 0, "ended_by": "duration", "errors": [], "warnings": [],
                    "game_tools": ["rah_demo_score_add"], "calls": [
                        {"tool": "rah_demo_score_add", "t": 0, "frame": 0, "result": {"score": 3}},
                        {"tool": "rah_demo_score_add", "t": 0.1, "frame": 6, "result": {"score": 8}}]}
            if self.defect == "game result":
                data["calls"][1]["result"] = {"score": 5}
            return data
        raise AssertionError("unmodelled call")

    def request(self, client, method, params=None, **kwargs):
        name = params["name"]
        if name == "other_name":
            return success({}) if self.defect == "prefix callable" else {"error": {"code": -32602}}
        if name == "rah_demo_fail":
            return {"result": {"isError": self.defect != "failure success", "_meta": {"rah/log": []
                    if self.defect == "failure log" else [{"error": True, "text": "RAH demo failure"}]}}}
        raise AssertionError("unmodelled request")

    def close(self):
        self.closed = True
        return 1 if self.defect == "shutdown" else 0


class AddonsOrchestration(unittest.TestCase):
    def run_suite(self, defect=None, deny=False):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            project = root / "source"
            project.mkdir()
            (project / "project.godot").write_text("fixture")
            manifest = project / "addons/rah_demo/rah_tools.cfg"
            manifest.parent.mkdir(parents=True)
            manifest.write_text((gates.REPO / "tests/fixtures/addon_api/addons/rah_demo/rah_tools.cfg").read_text())
            sandbox = Sandbox(root, defect, deny)
            with patch.object(gates, "fresh_fixture", return_value=project), \
                    patch.object(gates, "start_client", return_value=sandbox) as start, \
                    patch.object(gates, "initialize", return_value={"result": {}}), \
                    patch.object(gates, "addons_listing", side_effect=lambda c: sandbox.listing()), \
                    patch.object(gates, "addons_call", side_effect=sandbox.call), \
                    patch.object(gates, "addons_request", side_effect=sandbox.request), \
                    patch.object(gates, "addons_pending_cancel"), \
                    patch.object(gates.time, "sleep"):
                problems = gates.addons_suite(SimpleNamespace(work=root), root, deny=deny)
            self.assertTrue(sandbox.closed)
            self.assertEqual(start.call_args.kwargs["deny"], "network" if deny else None)
            self.assertTrue(start.call_args.kwargs["test_tools"])
            self.assertEqual(start.call_args.kwargs["env_overlay"], {"RAH_TEST_TOOLS": "1"})
            return problems

    def test_complete_fixture_and_separate_denial_session(self):
        self.assertEqual(self.run_suite(), [])
        self.assertEqual(self.run_suite(deny=True), [])

    def test_each_contract_check_rejects_incorrect_implementation(self):
        for defect in ("initial visible", "hidden callable", "core hidden", "jobs missing", "jobs initially hidden", "generated missing", "group state", "group tools", "group generated",
                       "no notification", "prefix listed", "prefix callable", "prefix log", "echo",
                       "failure success", "failure log", "transaction missing", "transaction history",
                       "write bytes", "revert", "no progress", "job result", "cancel ignored", "no write lock",
                       "write job transaction", "write job revert", "lock retained", "generated docs", "generated schema",
                       "setting required", "setting typed", "setting default", "setting docs", "engine docs", "setting result", "setting fallback",
                       "reload unchanged", "reload restore",
                       "generated result", "generated total", "game result", "disabled visible", "shutdown"):
            with self.subTest(defect=defect):
                self.assertTrue(self.run_suite(defect), defect)
        for defect in ("deny missing", "deny ignored"):
            with self.subTest(defect=defect):
                self.assertTrue(self.run_suite(defect, deny=True), defect)

    def test_groups_finish_before_later_slice_requirements(self):
        self.assertEqual(self.run_suite("jobs missing"), ["slow job: job control tools missing"])
        self.assertEqual(self.run_suite("jobs initially hidden"), ["slow job: job control tools missing"])
        self.assertEqual(self.run_suite("generated missing"), ["generated tools: generated tools missing"])
        self.assertEqual(self.run_suite("jobs missing", deny=True), [])
        self.assertEqual(self.run_suite("generated missing", deny=True), [])

    def test_gate_runs_both_sessions_and_stock_even_after_failure(self):
        with patch.object(gates, "addons_suite", side_effect=[["normal failed"], ["deny failed"]]) as suite, \
                patch.object(gates, "addons_stock", return_value=["stock failed"]) as stock, \
                patch.object(gates, "addons_rah_clean", return_value=["RAH clean failed"]) as clean, \
                patch.object(gates, "addons_overlays", return_value=["overlays failed"]) as overlays, \
                patch.object(gates, "record") as record:
            gates.gate_addons(None, Path("scratch"))
        self.assertEqual(suite.call_count, 2)
        self.assertEqual(suite.call_args_list[1].kwargs, {"deny": True})
        stock.assert_called_once()
        clean.assert_called_once()
        overlays.assert_called_once()
        self.assertEqual(record.call_args.args, ("addons", False, "normal failed; deny failed; stock failed; RAH clean failed; overlays failed"))

    def test_main_dispatches_addons_and_default_orders_it_after_playtest(self):
        names = ("boundary", "unit", "api", "run", "mcp", "protocol", "edit", "nodes", "differential",
                 "handoff", "live", "playtest", "addons", "adapters", "restart", "isolation", "paths")
        if gates.os.name == "nt":
            names += ("gpu", "parity")
        from contextlib import ExitStack, redirect_stdout
        from io import StringIO
        for arguments in (("addons",), ()):
            with tempfile.TemporaryDirectory() as folder, ExitStack() as stack:
                stack.enter_context(patch.object(gates, "gate_lock"))
                observed = []
                for name in names:
                    stack.enter_context(patch.object(gates, "gate_" + name,
                        side_effect=lambda *args, name=name: observed.append(name)))
                stack.enter_context(patch.object(gates.rah_build, "Config", return_value=SimpleNamespace(work=Path(folder))))
                stack.enter_context(patch.object(sys, "argv", ["rah_gates.py", *arguments]))
                stack.enter_context(patch.object(gates, "results", []))
                stack.enter_context(redirect_stdout(StringIO()))
                self.assertEqual(gates.main(), 0)
                self.assertEqual(observed, list(arguments or names))


class AddonsHelpers(unittest.TestCase):
    def test_notifications_before_and_after_reply_and_missing(self):
        note = {"method": "notifications/tools/list_changed"}
        reply = {"id": 1, **success({})}
        for messages in ([note, reply], [reply, note]):
            self.assertEqual(gates.addons_request(Client(messages), "tools/call", changed=True), reply)
        for messages in ([reply], [note], []):
            with self.assertRaises(gates.AddonsFailure):
                gates.addons_request(Client(messages), "tools/call", changed=True)

    def test_refusals_must_be_tool_errors_with_exact_code_and_detail(self):
        gates.addons_reply(refusal("not_enabled", "use addons_enable"), "not_enabled", "addons_enable")
        for reply in (success({"details": {"code": "not_enabled"}}), refusal("unknown_tool", "addons_enable"),
                      refusal("not_enabled"), {"error": {"code": -32602}}, {}):
            with self.assertRaises(gates.AddonsFailure):
                gates.addons_reply(reply, "not_enabled", "addons_enable")
        for reply in (refusal("failed"), {"error": {}}, {"result": {}}):
            with self.assertRaises(gates.AddonsFailure):
                gates.addons_reply(reply)

    def test_group_array_contract_rejects_legacy_envelope_and_wrong_membership(self):
        group = {"id": "rah_demo", "enabled": False, "tools": sorted(gates.ADDON_MANUAL), "generated": []}
        gates.addons_group([group], False, generated=False)
        for rows in ({"addons": [group]}, None, [], [group, group],
                     [{**group, "enabled": True}], [{**group, "tools": []}],
                     [{**group, "generated": sorted(gates.ADDON_GENERATED)}]):
            with self.subTest(rows=rows), self.assertRaises(gates.AddonsFailure):
                gates.addons_group(rows, False, generated=False)

    def test_generated_schema_names_types_required_strictness_and_docs(self):
        descriptor = {"inputSchema": {"type": "object", "additionalProperties": False,
                      "properties": {"a": {"type": "integer"}, "b": {"type": "integer"}},
                      "required": ["a", "b"]}, "description": "Adds two integers."}
        gates.addons_generated(descriptor, {"a": "integer", "b": "integer"}, "Adds two integers.")
        variants = []
        for field, value in (("type", "array"), ("additionalProperties", True), ("required", ["a"]),
                             ("properties", {"x": {"type": "integer"}, "b": {"type": "integer"}}),
                             ("properties", {"a": {"type": "number"}, "b": {"type": "integer"}})):
            wrong = copy.deepcopy(descriptor)
            wrong["inputSchema"][field] = value
            variants.append(wrong)
        variants.extend([{**descriptor, "description": ""}, {**descriptor, "description": "Generic tool."}])
        for wrong in variants:
            with self.subTest(wrong=wrong), self.assertRaises(gates.AddonsFailure):
                gates.addons_generated(wrong, {"a": "integer", "b": "integer"}, "Adds two integers.")
        gates.addons_generated({"inputSchema": {"type": "object", "additionalProperties": False,
                                "properties": {}, "required": []}, "description": "Total."}, {}, "Total.")

    def test_job_status_rejects_bad_identity_fields_state_and_progress(self):
        gates.addons_status(status(), "one", "rah_demo_slow")
        for field, value in (("job", "stale"), ("tool", "other"), ("state", "complete"),
                             ("progress", True), ("progress", -0.1), ("progress", 1.1),
                             ("progress", float("nan")), ("progress", float("inf")), ("message", 1)):
            with self.subTest(field=field, value=value), self.assertRaises(gates.AddonsFailure):
                gates.addons_status({**status(), field: value}, "one", "rah_demo_slow")
        for field in ("started", "finished"):
            wrong = status(); del wrong[field]
            with self.assertRaises(gates.AddonsFailure):
                gates.addons_status(wrong, "one", "rah_demo_slow")

    def test_generated_singleton_requires_only_name_and_accepts_any_json_default(self):
        descriptor = {"description": "Engine documentation.", "inputSchema": {
            "type": "object", "additionalProperties": False, "required": ["name"],
            "properties": {"name": {"type": "string"}, "default_value": {"additionalProperties": True, "default": None}}}}
        gates.addons_generated(descriptor, {"name": "string", "default_value": None},
                               "Engine documentation.", required={"name"})
        for field, value in (("type", "string"), ("additionalProperties", False)):
            wrong = copy.deepcopy(descriptor)
            wrong["inputSchema"]["properties"]["default_value"][field] = value
            with self.assertRaises(gates.AddonsFailure):
                gates.addons_generated(wrong, {"name": "string", "default_value": None},
                                       "Engine documentation.", required={"name"})

    def wait(self, rows, cancel=False, during=None):
        calls = []
        iterator = iter(rows)

        def call(client, name, args):
            calls.append(name)
            return {} if name == "job_cancel" else next(iterator)

        with patch.object(gates, "addons_call", side_effect=call), patch.object(gates.time, "sleep"):
            result = gates.addons_wait_job(None, "one", "rah_demo_slow", cancel=cancel, during=during)
        return result, calls

    def test_progress_before_result_and_cancel_must_end_cancelled(self):
        result, calls = self.wait([status(), status("done", 1)])
        self.assertEqual(result["state"], "done")
        self.assertNotIn("job_result", calls)
        result, calls = self.wait([status(), status("cancelled", 0.25)], cancel=True)
        self.assertEqual(calls, ["job_status", "job_cancel", "job_status"])
        for rows, cancel in (([status("done", 1)], False),
                             ([status("running", 0), status("done", 1)], False),
                             ([status(), status("done", 1)], True),
                             ([status(), status("failed", 1)], False),
                             ([status(), status("running", 0.1)], False)):
            with self.subTest(rows=rows, cancel=cancel), self.assertRaises(gates.AddonsFailure):
                self.wait(rows, cancel)

    def test_lock_probe_occurs_while_running_and_not_at_terminal(self):
        observed = []
        self.wait([status(), status("done", 1)], during=lambda: observed.append("lock"))
        self.assertEqual(observed, ["lock"])
        with self.assertRaises(gates.AddonsFailure):
            self.wait([status("done", 1)], during=lambda: observed.append("late"))
        self.assertEqual(observed, ["lock"])

    def test_job_has_wall_clock_deadline(self):
        with patch.object(gates.time, "monotonic", side_effect=[0, 31]):
            with self.assertRaisesRegex(gates.AddonsFailure, "deadline"):
                gates.addons_wait_job(None, "one", "rah_demo_slow")

    def test_game_calls_require_clean_run_listing_order_timestamps_frames_and_results(self):
        good = {"exit_code": 0, "ended_by": "duration", "errors": [], "warnings": [],
                "game_tools": ["rah_demo_score_add"], "calls": [
                    {"tool": "rah_demo_score_add", "t": 0, "frame": 0, "result": {"score": 3}},
                    {"tool": "rah_demo_score_add", "t": 0.1, "frame": 6, "result": {"score": 8}}]}
        gates.addons_game(good)
        wrongs = []
        for key, value in (("exit_code", 1), ("ended_by", "timeout"), ("errors", [{}]),
                           ("warnings", [{}]), ("game_tools", []), ("calls", [])):
            wrongs.append({**good, key: value})
        for key, value in (("tool", "other"), ("t", 0.2), ("frame", 7), ("frame", True),
                           ("result", {"score": 5}), ("error", {})):
            wrong = copy.deepcopy(good)
            wrong["calls"][1][key] = value
            wrongs.append(wrong)
        wrongs.append({**good, "calls": list(reversed(good["calls"]))})
        for wrong in wrongs:
            with self.subTest(wrong=wrong), self.assertRaises(gates.AddonsFailure):
                gates.addons_game(wrong)

    def test_transaction_needs_actual_file_delta_matching_envelope_and_one_history_row(self):
        before, after = {"main.gd": "original"}, {"main.gd": "original", "demo_out.txt": "new"}
        data = {"transaction": {"id": 1, "changed": ["res://demo_out.txt"]},
                "new_warnings": [], "dependents_checked": []}
        rows = [{"id": 1, "tool": "rah_demo_write"}]
        gates.addons_transaction(data, before, after, [], rows, "rah_demo_write")
        wrongs = [({**data, "transaction": None}, after, rows),
                  (data, before, rows), (data, {**after, "other": "extra"}, rows),
                  (data, {**after, "main.gd": "changed"}, rows), (data, after, []),
                  (data, after, [{"id": 2, "tool": "rah_demo_write"}]),
                  (data, after, [{"id": 1, "tool": "external"}]), (data, after, rows + rows)]
        for wrong, files, history in wrongs:
            with self.subTest(files=files, history=history), self.assertRaises(gates.AddonsFailure):
                gates.addons_transaction(wrong, before, files, [], history, "rah_demo_write")

    def test_unexpected_exception_and_shutdown_text_cannot_reach_report(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            with patch.object(gates, "fresh_fixture", side_effect=RuntimeError("private detail")):
                problems = gates.addons_suite(None, root)
                self.assertEqual(problems, ["setup: operation failed"])
            with patch.object(gates, "fresh_fixture", side_effect=RuntimeError("private detail")):
                self.assertEqual(gates.addons_stock(None, root), ["stock check unavailable"])

    def test_start_client_passes_deny_as_launcher_flag(self):
        with patch.object(gates, "MCPClient") as client:
            gates.start_client(SimpleNamespace(work=Path("build")), Path("project"), Path("data"),
                               "test", deny="network")
        cmd = client.call_args.args[0]
        self.assertEqual(cmd[-2:], ["--deny", "network"])

    def test_stock_uses_stock_editor_fresh_copy_isolation_and_both_bounded_phases(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / ".godot").mkdir()
            (root / ".godot/global_script_class_cache.cfg").write_text(
                '"class": &"DemoMath"\n"class": &"DemoData"')
            with patch.object(gates, "fresh_fixture", return_value=root) as fresh, \
                    patch.object(gates, "run_bounded", side_effect=[
                        (0, "RAH addon fixture editor quit\n"),
                        (0, "RAH addon fixture editor quit\n"),
                        (0, "RAH addon fixture game quit\n")]) as run, \
                    patch.object(gates, "isolated_env", return_value={"isolated": "yes"}), \
                    patch.object(gates, "problem_lines", return_value=[]) as problems:
                self.assertEqual(gates.addons_stock(SimpleNamespace(work=Path("build")), root), [])
            self.assertEqual(fresh.call_count, 2)
            self.assertNotEqual(fresh.call_args_list[0].args[1], fresh.call_args_list[1].args[1])
            self.assertEqual(run.call_count, 3)
            for index, invocation in enumerate(run.call_args_list):
                cmd, cwd, env, timeout = invocation.args
                self.assertEqual(Path(cmd[0]), Path("build") / "stock" / gates.CONSOLE_EXE)
                self.assertEqual("--editor" in cmd, index < 2)
                self.assertEqual(cmd[cmd.index("--audio-driver") + 1], "Dummy")
                self.assertGreaterEqual(int(cmd[cmd.index("--quit-after") + 1]), 2)
                self.assertNotIn("-d", cmd)
                self.assertEqual(env, {"isolated": "yes"})
                self.assertGreater(timeout, 0)
            problems.assert_not_called()
            self.assertTrue(all(call.kwargs == {"merge_output": True} for call in run.call_args_list))

    def test_stock_rejects_either_phase_failure_warning_and_timeout_without_leaking_text(self):
        for first, second in (((1, "private"), (0, "")), ((0, ""), (-999, "private")),
                              ((0, "WARNING: private"), (0, "")), ((0, ""), (0, "ERROR: private"))):
            with tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                with patch.object(gates, "fresh_fixture", return_value=root), \
                        patch.dict(gates.os.environ, {"USERNAME": "private"}), \
                        patch.object(gates, "run_bounded", side_effect=[first, second]):
                    problems = gates.addons_stock(SimpleNamespace(work=root), root)
                self.assertTrue(problems)
                self.assertNotIn("private", str(problems))


class AddonsPendingCancel(unittest.TestCase):
    def run_controls(self, defect=None):
        class PendingClient:
            def __init__(self):
                self.sent = []
                self.messages = []
            def send(self, method, params):
                self.sent.append((method, params))
                rid = len(self.sent)
                if rid == 2:
                    reply = success({"state": "running" if defect == "cancel" else "cancelled"})
                    self.messages.append({"id": rid, **reply})
                if rid == 3:
                    if defect == "early run":
                        self.messages.insert(0, {"id": 1, **success({})})
                    self.messages.append({"id": rid, **(success({}) if defect == "result" else refusal("cancelled"))})
                if rid == 4:
                    self.messages.extend([{"id": 1, **success({"ended_by": "duration" if defect == "run" else "stopped"})},
                                          {"id": 4, **success({"stopped": defect != "stop"})}])
                return rid
            def wait_for(self, predicate, timeout):
                if defect == "timeout":
                    return None
                while self.messages:
                    message = self.messages.pop(0)
                    if predicate(message):
                        return message
                return None
        client = PendingClient()
        state = {"state": "running", "progress": 0.25}
        if defect == "not suspended":
            state["state"] = "done"
        with patch.object(gates, "addons_call", side_effect=[{"job": "held"}, state]):
            gates.addons_pending_cancel(client)
        self.assertEqual([p[1]["name"] for p in client.sent], ["game_run", "job_cancel", "job_result", "game_stop"])
        self.assertEqual(client.sent[1][1]["arguments"], {"job": "held", "force": True})

    def test_real_coroutine_cancel_controls_overtake_run_and_preserve_stop(self):
        self.run_controls()

    def test_pending_run_cancel_checks_reject_wrong_order_result_and_timeout(self):
        for defect in ("cancel", "early run", "result", "run", "stop", "timeout", "not suspended"):
            with self.subTest(defect=defect), self.assertRaises(gates.AddonsFailure):
                self.run_controls(defect)


class AddonsStockExit(unittest.TestCase):
    def check_exit(self, code, *, completed=True, flavor="stock", output="", marker="RAH addon fixture editor quit"):
        from contextlib import redirect_stdout
        from io import StringIO
        notes, printed = [], StringIO()
        with redirect_stdout(printed):
            problems = gates.addons_stock_exit(code, flavor, completed, output, "stock import", notes, marker=marker)
        return problems, notes, printed.getvalue()

    def test_unknown_access_violation_is_only_retry_eligible_and_never_clean(self):
        for code in (0xc0000005, 0xc0000005 - 2**32):
            problems, notes, printed = self.check_exit(code, output="RAH addon fixture editor quit\n")
            self.assertTrue(problems)
            self.assertEqual(notes, ["unknown"])
            self.assertIn("[NOTE] stock/unknown", printed)
            for kwargs in ({"completed": False}, {"flavor": "rah"},
                           {"output": "ERROR: fixture failure"}, {"output": "WARNING: fixture warning"}):
                with self.subTest(code=code, kwargs=kwargs):
                    problems, notes, printed = self.check_exit(code, **kwargs)
                    self.assertTrue(problems)
                    self.assertEqual(notes, [])
                    self.assertEqual(printed, "")
        for code in (1, -999, None, 0xc0000409):
            self.assertTrue(self.check_exit(code)[0])
        self.assertTrue(self.check_exit(0, completed=False)[0])

    def test_failure_retains_code_and_sanitized_problem_lines(self):
        with tempfile.TemporaryDirectory() as folder:
            output = "ERROR: could not load " + str(Path(folder) / "folder with spaces" / "asset.tres")
            problems, notes, _ = self.check_exit(1, output=output)
        self.assertIn("exit 1", problems[0])
        self.assertIn("ERROR: could not load <local path>", problems[0])
        self.assertNotIn(folder, problems[0])
        self.assertEqual(notes, [])
        self.assertIn("timeout", self.check_exit(-999)[0][0])
        self.assertEqual(gates.addons_stock_diagnostic("ERROR: res://demo_math.gd"),
                         "ERROR: res://demo_math.gd")

    def test_diagnostics_before_and_after_each_phase_marker(self):
        known = 'WARNING: ObjectDB instances leaked at exit (run with --verbose for details).'
        for phase in ("editor", "game"):
            marker = f"RAH addon fixture {phase} quit\n"
            for warning in (known, "ERROR: fixture failure", "WARNING: fixture warning"):
                with self.subTest(phase=phase, warning=warning):
                    self.assertTrue(self.check_exit(0, output=warning + "\n" + marker, marker=marker.strip())[0])
            problems, notes, printed = self.check_exit(0, output=marker + known + "\n" + known, marker=marker.strip())
            self.assertEqual(problems, [])
            self.assertEqual(notes, [])  # diagnostic notes must not trigger crash retries
            self.assertIn("[NOTE] addons-stock/STOCK-EXIT-26.3", printed)
            self.assertIn("shutdown diagnostics: 2", printed)
            self.assertTrue(self.check_exit(0, output=marker + "WARNING: unknown shutdown", marker=marker.strip())[0])
            self.assertTrue(self.check_exit(0, flavor="rah", output=marker + known, marker=marker.strip())[0])
            self.assertEqual(self.check_exit(0, flavor="rah", output=marker, marker=marker.strip()), ([], [], ""))

    def test_each_stock_shutdown_pattern_is_visible_and_phase_scoped(self):
        messages = [
            'WARNING: 1 RIDs of type "Canvas" were leaked.',
            'WARNING: 2 RIDs of type "CanvasItem" were leaked.',
            "ERROR: 1 RID allocations of type 'struct RendererViewport::Viewport' were leaked at exit.",
            "ERROR: 1 RID allocations of type 'struct RendererDummy::TextureStorage::DummyTexture * __ptr64' were leaked at exit.",
            "ERROR: 1 RID allocations of type 'struct TextServerAdvanced::ShapedTextDataAdvanced * __ptr64' were leaked at exit.",
            "ERROR: 1 RID allocations of type 'struct TextServerAdvanced::FontAdvanced * __ptr64' were leaked at exit.",
            'WARNING: ObjectDB instances leaked at exit (run with --verbose for details).',
        ]
        for phase in ("editor", "game"):
            marker = f"RAH addon fixture {phase} quit"
            other = "RAH addon fixture " + ("game" if phase == "editor" else "editor") + " quit"
            for message in messages:
                with self.subTest(phase=phase, message=message):
                    before = self.check_exit(0, output=message + "\n" + marker, marker=marker)
                    self.assertTrue(before[0])
                    self.assertEqual(before[2], "")
                    after = self.check_exit(0, output=marker + "\n" + message, marker=marker)
                    self.assertEqual(after[0], [])
                    self.assertIn("shutdown diagnostics: 1", after[2])
                    self.assertTrue(self.check_exit(0, flavor="rah", output=marker + "\n" + message, marker=marker)[0])
                    self.assertTrue(self.check_exit(0, output=other + "\n" + message + "\n" + marker, marker=marker)[0])

    def test_rah_clean_checks_editor_and_game_including_shutdown(self):
        known = 'WARNING: ObjectDB instances leaked at exit (run with --verbose for details).'
        for phase in ("editor", "game"):
            for placement in ("before", "after"):
                with self.subTest(phase=phase, placement=placement), tempfile.TemporaryDirectory() as folder:
                    root = Path(folder)
                    (root / ".godot").mkdir()
                    (root / ".godot/global_script_class_cache.cfg").write_text(
                        '\n'.join('"class": &"' + n + '"' for n in ("DemoMath", "DemoData")))
                    def run(cmd, *_args, **kwargs):
                        self.assertTrue(kwargs["merge_output"])
                        current = "editor" if "--editor" in cmd else "game"
                        marker = f"RAH addon fixture {current} quit\n"
                        output = marker
                        if current == phase:
                            output = known + "\n" + marker if placement == "before" else marker + known
                        return 0, output
                    with patch.object(gates, "fresh_fixture", return_value=root), \
                            patch.object(gates, "run_bounded", side_effect=run) as bounded:
                        problems = gates.addons_rah_clean(SimpleNamespace(work=root), root)
                    self.assertEqual(len(problems), 1)
                    self.assertIn("RAH " + ("import" if phase == "editor" else "game"), problems[0])
                    self.assertEqual(bounded.call_count, 2)

    def stock_runs(self, import_results, game_results=((0, ""),), names=("DemoMath", "DemoData")):
        from contextlib import redirect_stdout
        from io import StringIO
        imports, games = iter(import_results), iter(game_results)
        preparations = []
        def run(cmd, *_args, **_kwargs):
            if "--editor" in cmd:
                # Distinguish import trials from the fresh game's preparation.
                if "game-" in cmd[cmd.index("--path") + 1]:
                    preparations.append(True)
                    return 0, "RAH addon fixture editor quit\n"
                code, output = next(imports)
                if code == 0 and not output:
                    output = "RAH addon fixture editor quit\n"
                return code, output
            code, output = next(games)
            if code == 0 and not output:
                output = "RAH addon fixture game quit\n"
            return code, output
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            def fresh(_tmp, name, _fixture):
                project = root / name
                (project / ".godot").mkdir(parents=True)
                (project / ".godot/global_script_class_cache.cfg").write_text(
                    "\n".join('"class": &"' + n + '"' for n in names))
                return project
            with patch.object(gates, "fresh_fixture", side_effect=fresh) as copies, \
                    patch.object(gates, "run_bounded", side_effect=run) as bounded, \
                    redirect_stdout(StringIO()) as printed:
                problems = gates.addons_stock(SimpleNamespace(work=root), root)
            return problems, printed.getvalue(), copies.call_count, bounded.call_count

    def test_import_crash_needs_class_cache_marker_and_clean_fresh_rerun(self):
        marker = "RAH addon fixture editor quit\n"
        for names in (("DemoMath",), ("DemoData",), ()):
            problems, printed, _, _ = self.stock_runs([(0xc0000005, marker)], names=names)
            self.assertTrue(problems)
            self.assertNotIn("[NOTE]", printed)
        problems, printed, copies, _ = self.stock_runs([(0xc0000005, marker), (0, "")])
        self.assertEqual(problems, [])
        self.assertIn("[NOTE] stock/unknown", printed)
        self.assertEqual(copies, 3)
        self.assertTrue(self.stock_runs([(0xc0000005, "")])[0])

    def test_crash_after_marker_without_clean_rerun_fails(self):
        marker = "RAH addon fixture editor quit\n"
        problems, printed, copies, _ = self.stock_runs([(0xc0000005, marker)] * 3)
        self.assertTrue(problems)
        self.assertEqual(printed.count("[NOTE] stock/unknown"), 3)
        self.assertEqual(copies, 4)  # three import trials plus independent game phase

    def test_game_crash_every_time_fails_and_clean_rerun_is_required(self):
        marker = "RAH addon fixture game quit\n"
        for codes, clean in (([(0xc0000005, marker)] * 3, False),
                             ([(0xc0000005, marker), (0, "")], True),
                             ([(0xc0000005, "RAH addon fixture editor quit\n")], False)):
            problems, printed, _, _ = self.stock_runs([(0, "")], codes)
            self.assertEqual(not problems, clean)
            if clean:
                self.assertIn("[NOTE] stock/unknown", printed)

    def test_non_access_violation_or_problem_line_fails_without_retry(self):
        for result in ((1, ""), (-999, ""), (0xc0000005, "ERROR: failed"),
                       (0, "WARNING: unexpected")):
            problems, printed, copies, _ = self.stock_runs([result])
            self.assertTrue(problems)
            self.assertEqual(printed, "")
            self.assertEqual(copies, 2)


class OverlayRecommendations(unittest.TestCase):
    def test_recommendations_require_identity_reason_and_matching_structured_result(self):
        row = {"kind": "verified_adapter", "addon": "rah_plain", "tool": "rah_plain_write", "reason": "observed write"}
        reply = {"result": {"structuredContent": {"recommendations": [row]}, "_meta": {"rah/recommendations": [row]}}}
        gates.addons_recommendation(reply, "rah_plain_write", True)
        gates.addons_recommendation(success({}), "rah_plain_write", False)
        for field, value in (("kind", "other"), ("addon", "other"), ("tool", "other"), ("reason", "")):
            wrong = copy.deepcopy(reply)
            wrong["result"]["_meta"]["rah/recommendations"][0][field] = value
            with self.subTest(field=field), self.assertRaises(gates.AddonsFailure):
                gates.addons_recommendation(wrong, "rah_plain_write", True)
        wrong = copy.deepcopy(reply)
        wrong["result"]["structuredContent"] = {}
        with self.assertRaises(gates.AddonsFailure):
            gates.addons_recommendation(wrong, "rah_plain_write", True)
        with self.assertRaises(gates.AddonsFailure):
            gates.addons_recommendation(reply, "rah_plain_write", False)
        with self.assertRaises(gates.AddonsFailure):
            gates.addons_recommendation(success({}), "rah_plain_write", True)

    def test_failed_results_retain_recommendation_metadata(self):
        row = {"kind": "verified_adapter", "addon": "rah_plain", "tool": "rah_plain_corrupt", "reason": "rollback"}
        reply = {"result": {"isError": True, "_meta": {"rah/recommendations": [row]}}}
        gates.addons_recommendation(reply, "rah_plain_corrupt", True)
        reply["result"]["_meta"]["rah/recommendations"].append(row)
        with self.assertRaises(gates.AddonsFailure):
            gates.addons_recommendation(reply, "rah_plain_corrupt", True)

    def test_overlay_setup_failure_is_sanitized(self):
        with patch.object(gates, "fresh_fixture", side_effect=RuntimeError("private detail")):
            self.assertEqual(gates.addons_overlays(None, Path("unused")), ["setup: operation failed"])


if __name__ == "__main__":
    unittest.main()
