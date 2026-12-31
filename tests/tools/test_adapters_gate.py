"""Adapters gate fault injection without requiring editor binaries.

`AdapterFake` is a small stateful model of the sandbox editor and its launcher's replay sandbox: the fixture add-on's dock,
tool menu and two bound methods, the recordings it stages, the adapter it saves into the workspace, the verification state
of each operation, one scene with an undo history, and the transactions of every write. Every fault in `ADAPTER_FAULTS`
flips one rule of that model; the scenario must fail on each, with that fault's own message, and on none of them with
another fault's message.
"""
import hashlib
import json
import re
import shutil
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_gates as gates
from gates import adapters as adapters_gate

REPO = Path(__file__).resolve().parents[2]
FIXTURE = REPO / "tests" / "fixtures" / "adapters"
ID = "adapter_fixture"
SCENE = "res://main.tscn"
UNDO = "Adapter Fixture Rename"
LEAK = "C:" + "\\Users\\someone\\project"  # A local path, built so this file never spells one out.
HOME_LEAK = "/" + "ho" + "me/someone/project"  # A Unix home folder and a drive mount, built the same way.
MOUNT_LEAK = "/" + "c" + "/work/project"
CONTROLS = (("NoteInput", "LineEdit", "set"), ("StampButton", "Button", "press"), ("RenameButton", "Button", "press"),
            ("ExternalButton", "Button", "press"), ("UnknownDialogButton", "Button", "press"),
            ("WriteOnlyViaButton", "Button", "press"))
CONTROL_OF = {"StampButton": "stamp", "RenameButton": "rename", "ExternalButton": "external",
              "UnknownDialogButton": "surprise", "WriteOnlyViaButton": "marker", "Adapter Fixture Ping": "ping"}
DIALOGS = {"rename": ("ConfirmationDialog", "Confirm Rename", "Apply status title?", ["Cancel", "OK"]),
           "surprise": ("AcceptDialog", "Unexpected Prompt", "Unhandled confirmation", ["OK"])}
CORE_FLAGS = {"addons_adapter_draft": (True, False), "addons_adapter_record": (True, True),
              "addons_adapter_save": (False, False), "addons_adapter_verify": (True, True)}


def sha(text):
    return hashlib.sha256(text.encode()).hexdigest()


def refusal(code, message, **details):
    return {"isError": True, "content": [{"type": "text", "text": message + "\ndetails: " + json.dumps({"code": code, **details})}]}


class AdapterFake:
    """The sandbox editor, its replay sandbox and the fixture add-on: in memory, plus the real workspace files."""

    def __init__(self, root: Path, fault: str | None = None):
        self.root, self.fault = root, fault
        self.project, self.workspace = root / "project", root / "workspace"
        for folder in (self.project, self.workspace):
            shutil.copytree(FIXTURE, folder)
        if fault == "v2_text":
            # One of the three texts the version 2 mutation replaces is not there any more (the add-on's own meaning is unchanged).
            gd = self.workspace / "addons" / ID / "plugin.gd"
            gd.write_text(gd.read_text(encoding="utf-8").replace("MARKER_TEXT: String", "MARKER_TEXT : String"), encoding="utf-8")
        self.user = root / "user"
        self.user.mkdir()
        self.enabled = fault == "enabled_at_start"
        self.ops: dict[str, dict] = {}
        self.staged: dict[str, dict] = {}
        self.saved: set[str] = set()
        self.jobs: dict[str, dict] = {}
        self.transactions: dict[int, dict] = {}
        self.counter = 0
        self.tools_changed = False
        self.label, self.history, self.position, self.unsaved = "initial", [], -1, False
        self.fingerprint = self.plugin_fingerprint()
        self.calls: list[str] = []
        self.replays = 0  # Replay editors started: one per recording and per verification of one operation.

    # -- the add-on ----------------------------------------------------------------------------

    def plugin_fingerprint(self):
        return sha("".join((self.workspace / "addons" / ID / name).read_text(encoding="utf-8") for name in ("plugin.cfg", "plugin.gd")))

    def plugin(self):
        cfg = (self.workspace / "addons" / ID / "plugin.cfg").read_text(encoding="utf-8")
        gd = (self.workspace / "addons" / ID / "plugin.gd").read_text(encoding="utf-8")
        found = lambda name: re.search(name + r'\s*:\s*String\s*=\s*"([^"]*)"', gd).group(1)  # noqa: E731
        return {"version": re.search(r'version="([^"]*)"', cfg).group(1), "stamp": found("STAMP_PREFIX"),
                "marker": found("MARKER_TEXT"), "ping": found("PING_TEXT")}

    def output(self, control, note):
        """What the button of this control writes into the workspace, given the add-on as it is on disk now."""
        plugin = self.plugin()
        return {"stamp": {"stamped.txt": plugin["stamp"] + note}, "marker": {"marker.txt": plugin["marker"]},
                "ping": {"menu_ping.txt": plugin["ping"]}}.get(control, {})

    # -- the protocol --------------------------------------------------------------------------

    def request(self, name, arguments, changed=False):
        self.calls.append(name)
        self.refresh()
        result = getattr(self, "tool_" + name, self.tool_unknown)(arguments)
        if "isError" not in result:
            result = {"structuredContent": result}
        if changed and not self.tools_changed:
            raise adapters_gate.AdapterFailure("list_changed missing")
        self.tools_changed = False
        return result

    def tool_unknown(self, arguments):
        return refusal("unknown_tool", "unknown tool")

    def refresh(self):
        """A call's refresh sees an add-on that changed on disk: every op waits for verification again."""
        fingerprint = self.plugin_fingerprint()
        if fingerprint == self.fingerprint:
            return
        self.fingerprint = fingerprint
        for op, row in self.ops.items():
            if not (self.fault == "bump_callable" and op in ("stamp_note", "emit_marker")):
                self.pend(row, {"reason": "fingerprint_changed", "pins": ["plugin_version", "addon_hash"]})

    def pend(self, row, diff):
        self.replays += 1
        row.update(state="verifying", diff=diff, polls=2)

    def verdict(self, op, row):
        """Replay every sample against the add-on as it is now and compare it with what was recorded."""
        row["diff"] = {}
        row["state"] = "verified"
        differences = []
        for sample in row["samples"]:
            for path, text in self.output(row["control"], sample["note"]).items():
                if text != sample["expected"].get(path):
                    differences.append({"kind": "files", "path": "res://" + path, "expected": sha(sample["expected"].get(path, "")), "actual": sha(text)})
        mismatch = bool(differences) and self.fault != "no_mismatch"
        after_rename = op == "stamp_note" and "rename_status" in self.ops and "emit_marker" not in self.ops
        if self.fault == "settle_stamp" and after_rename:
            mismatch, differences = True, [{"kind": "files", "path": "res://stamped.txt", "expected": "written", "actual": "unchanged"}]
        if self.fault == "settle_ping" and op == "stamp_note" and "tool_menu_ping" in self.ops and "write_external" not in self.ops:
            mismatch, differences = True, [{"kind": "files", "path": "res://stamped.txt", "expected": "written", "actual": "unchanged"}]
        if self.fault == "settle_marker" and op == "rename_status" and "emit_marker" in self.ops and "tool_menu_ping" not in self.ops:
            mismatch, differences = True, [{"kind": "files", "path": "res://main.tscn", "expected": "x", "actual": "y"}]
        if self.fault == "unchanged_mismatch" and op == "rename_status" and self.plugin()["version"] == "2.0":
            mismatch, differences = True, [{"kind": "files", "path": "res://main.tscn", "expected": "x", "actual": "y"}]
        if mismatch:
            row["state"] = "mismatch"
            row["diff"] = {"sample": row["samples"][0]["name"], "reason": "button",
                           "differences": [] if self.fault == "diff_missing" else differences}

    def poll(self):
        for op, row in self.ops.items():
            if row["state"] == "verifying":
                row["polls"] -= 1
                if row["polls"] <= 0:
                    self.verdict(op, row)

    # -- add-on groups -------------------------------------------------------------------------

    def tool_name(self, op):
        return ID + "_" + op

    def rows(self):
        rows = []
        for op in sorted(self.ops):
            row = self.ops[op]
            item = {"op": op, "source": "project", "route": row["route"], "state": row["state"],
                    "tool": self.tool_name(op) if row["route"] == "button" else row["binding"]}
            if row["state"] != "verified" and row["diff"]:
                item["diff"] = row["diff"]
            rows.append(item)
        if self.fault == "row_differs" and rows:
            rows[0]["source"] = "shipped"
        if self.fault == "row_route":
            for item in rows:
                if item["op"] == "emit_marker":
                    item["route"] = "method"
        if self.fault == "settle_ops" and "rename_status" in self.ops:
            rows.append({"op": "ghost", "source": "project", "route": "button", "state": "verified", "tool": ID + "_ghost"})
        return rows

    def op_tools(self):
        tools = [self.tool_name("stamp_note"), self.tool_name("rename_status")]
        tools.extend(self.tool_name(op) for op, row in self.ops.items() if row["route"] == "button" and self.tool_name(op) not in tools)
        return tools

    def generated(self):
        tools = [self.tool_name("stamp_note"), self.tool_name("rename_status")]
        if self.ops.get("rename_status", {}).get("route") == "button" and self.fault != "button_not_replaced":
            tools.remove(self.tool_name("rename_status"))
        if self.fault == "generated_lost" and "rename_status" not in self.ops:
            tools = []
        if self.fault == "method_lost_after" and "rename_status" in self.ops:
            tools = []
        return tools

    def tool_addons_list(self, arguments):
        self.poll()
        group = {"id": ID, "tools": self.op_tools() if self.enabled else [], "enabled": self.enabled,
                 "generated": self.generated() if self.enabled else []}
        if self.ops or self.fault == "adapters_early":
            group["adapters"] = {"source": "shipped" if self.fault == "source_differs" else "project", "ops": self.rows()}
        return {"value": [group]}

    def tool_addons_enable(self, arguments):
        self.enabled = True
        self.tools_changed = True
        result = {}
        if self.ops:
            result["adapter_jobs"] = [{"addon": ID, "op": "stamp_note", "job": "job-x"}] if self.fault == "reenable_jobs" else []
        elif self.fault == "enable_jobs":
            result["adapter_jobs"] = [{"addon": ID, "op": "stamp_note", "job": "job-x"}]
        return result

    def tool_addons_disable(self, arguments):
        self.enabled = False
        self.tools_changed = True
        return {}

    def tool_host_info(self, arguments):
        info = {"ready": True, "project": {"path": str(self.workspace)}, "paths": {} if self.fault == "no_user_path" else {"user_data": str(self.user)}}
        if self.fault != "no_adapter_api":
            info["adapter_api"] = 1
        return info

    def listing(self):
        tools = {}
        for name, (read_only, long_running) in CORE_FLAGS.items():
            if self.fault == "tool_missing" and name == "addons_adapter_record":
                continue
            meta = {"rah/contexts": ["data", "gpu"], "rah/long_running": long_running}
            if self.fault == "contexts_live" and name == "addons_adapter_verify":
                meta["rah/contexts"] = ["data", "gpu", "live"]
            if self.fault == "record_not_long" and name == "addons_adapter_record":
                meta["rah/long_running"] = False
            tools[name] = {"name": name, "annotations": {"readOnlyHint": True if self.fault == "save_readonly" and name == "addons_adapter_save" else read_only},
                           "_meta": meta}
        if not self.enabled:
            return tools
        for name in self.op_tools():
            op = name.removeprefix(ID + "_")
            row = self.ops.get(op)
            descriptor = {"name": name, "description": "Generated.", "annotations": {"readOnlyHint": False}, "_meta": {}}
            if row is not None and not (self.fault == "meta_missing" and op == "stamp_note"):
                state = "unverified" if self.fault == "rename_meta" and op == "rename_status" else row["state"]
                descriptor["_meta"]["rah/adapter"] = {"addon": ID, "op": op, "route": row["route"], "state": state}
            if row is not None and row["route"] == "button":
                descriptor["description"] = "Rename. Verified adapter: drives the add-on's own editor controls."
                properties = {"title": {"type": "string"}, "save": {"type": "boolean"}}
                if self.fault == "rename_schema":
                    properties.pop("save")
                if self.fault == "rename_descriptor":
                    descriptor["description"] = "Rename."
                descriptor["inputSchema"] = {"type": "object", "properties": properties, "required": ["title"], "additionalProperties": False}
            tools[name] = descriptor
        return tools

    # -- draft ---------------------------------------------------------------------------------

    def tool_addons_adapter_draft(self, arguments):
        if arguments.get("addon") != ID:
            return {"controls": [], "roots": []} if self.fault == "draft_unknown_addon" else refusal("not_found", "unknown add-on")
        limit, offset = arguments.get("limit", 100), arguments.get("offset", 0)
        if limit < 1 and self.fault != "draft_limit":
            return refusal("bad_argument", "invalid inventory limit or offset")
        controls = [{"locator": {"root": "dock:Adapter Fixture", "path": path, "class": cls}, "drive": drive, "visible": True,
                     "disabled": False, "fingerprint": "x"} for path, cls, drive in CONTROLS]
        controls.append({"locator": {"root": "tool_menu", "path": "Adapter Fixture Ping", "class": "PopupMenu", "text": "Adapter Fixture Ping"},
                         "drive": "menu", "visible": True, "disabled": False, "fingerprint": "y"})
        if self.fault == "draft_no_input":
            controls = controls[1:]
        if self.fault == "draft_no_menu_item":
            controls = controls[:-1]
        if self.fault == "draft_wrong_drive":
            controls[1]["drive"] = "menu"
        roots = [{"id": "dock:Adapter Fixture", "kind": "dock", "title": "Adapter Fixture", "class": "VBoxContainer", "fingerprint": "a"},
                 {"id": "tool_menu", "kind": "tool_menu", "title": "Tools", "class": "PopupMenu", "fingerprint": "b"}]
        if self.fault == "draft_dock_root":
            roots[0]["title"] = "Other"
        if self.fault == "draft_menu_kind":
            roots[1]["kind"] = "dock"
        if self.fault == "draft_roots":
            roots.append({"id": "bottom:Extra", "kind": "bottom", "title": "Extra", "class": "Control", "fingerprint": "c"})
        bindable = [self.tool_name("stamp_note"), self.tool_name("rename_status")] if self.enabled and self.fault != "draft_bindable" else []
        result = {"controls": controls[offset:offset + limit], "total": 99 if self.fault == "draft_total" else len(controls),
                  "truncated": offset + limit < len(controls) and self.fault != "draft_paging", "roots": roots,
                  "refused": [{"path": "X", "class": "Button", "code": "ambiguous_owner"}] if self.fault == "draft_refused" else [],
                  "addon": ID, "folder": LEAK if self.fault == "draft_path" else "res://addons/" + ID, "bindable_tools": bindable,
                  "step_keys": list(adapters_gate.ADAPTER_STEP_KEYS) + (["extra"] if self.fault == "draft_step_keys" else []),
                  "format": "[op.example]" if self.fault == "draft_format" else '[rah]\n\napi=1\nid="%s"\n' % ID}
        if self.fault == "draft_writes":
            (self.workspace / "draft-note.txt").write_text("x", encoding="utf-8")
        return result

    # -- jobs ----------------------------------------------------------------------------------

    def start(self, tool, outcome, state="done"):
        first = not self.jobs
        job = "job-%d" % (len(self.jobs) + 1)
        self.jobs[job] = {"tool": tool, "result": outcome, "state": state, "polls": 0}
        return {} if self.fault == "job_no_id" and first else {"job": job}

    def tool_job_status(self, arguments):
        job = self.jobs[arguments["job"]]
        job["polls"] += 1
        tool = "other_tool" if self.fault == "job_identity" else job["tool"]
        return {"job": arguments["job"], "tool": tool, "state": "running" if job["polls"] < 2 else job["state"], "progress": 1.0,
                "message": "", "started": 0, "finished": 0}

    def tool_job_result(self, arguments):
        return self.jobs[arguments["job"]]["result"]

    # -- record --------------------------------------------------------------------------------

    def surprise(self, arguments, control):
        """A dialog no handler answers: the recording fails and the replay changes nothing here."""
        self.replays += 1
        need = DIALOGS[control]
        dialog = {"buttons": need[3], "class": need[0], "code": "error" if self.fault == "surprise_not_reported" else "unknown_dialog",
                  "fields": [], "text": HOME_LEAK if self.fault == "surprise_unix_path" else (LEAK if self.fault == "surprise_path" else need[2]), "title": need[1]}
        if self.fault == "surprise_unnamed":
            dialog["class"], dialog["title"] = "Window", "Other"
        sample = {"sample": arguments["samples"][0]["name"], "ok": False,
                  "error": {"details": dialog, "message": "a dialog opened that the adapter does not name"}}
        if self.fault == "surprise_dirty":
            (self.workspace / "dirty.txt").write_text("x", encoding="utf-8")
        if self.fault == "surprise_rows":
            for row in self.ops.values():
                row["state"] = "unverified"
        code = "bad_argument" if self.fault == "surprise_code" else "record_failed"
        return self.start("addons_adapter_record", refusal(code, "a sample could not be recorded", samples=[sample]), "failed")

    def tool_addons_adapter_record(self, arguments):
        if arguments.get("addon") != ID:
            return refusal("not_found", "unknown add-on")
        op, steps, dialogs = arguments["op"], arguments["steps"], arguments.get("dialogs", [])
        control = CONTROL_OF.get(steps[-1]["target"]["path"], "")
        need = DIALOGS.get(control)
        if need is not None and not any(item.get("class") == need[0] for item in dialogs) and not (control == "surprise" and self.fault == "surprise_accepted"):
            return self.surprise(arguments, control)
        if self.fault == "record_writes":
            (self.workspace / "recorded.txt").write_text("x", encoding="utf-8")
        samples, reports, comparisons = [], [], []
        for sample in arguments["samples"]:
            args = sample.get("args", {})
            note = args.get("note", args.get("title", ""))
            samples.append({"name": sample["name"], "note": note, "args": args, "expected": self.output(control, note)})
            report = {"sample": sample["name"], "ok": True, "undo_check": ("differs" if self.fault == "rename_undo_check" else "restores") if control == "rename" else "n/a", "dialogs_seen": []}
            if control == "rename" and self.fault != "rename_dialog":
                report["dialogs_seen"] = [{"class": need[0], "title": need[1], "text": need[2], "buttons": need[3], "fields": [], "handler": 0}]
            if control == "stamp" and self.fault == "stamp_samples":
                report["dialogs_seen"] = [{"class": "AcceptDialog"}]
            reports.append(report)
            if arguments.get("binding"):
                differs = control == "rename"
                difference = {"kind": "files" if self.fault == "rename_difference" else "editor_history", "expected": {SCENE: [UNDO]}, "actual": {SCENE: []}}
                comparisons.append({"equivalent": not differs, "differences": [difference] if differs else [], "sample": sample["name"]})
        route = "method" if arguments.get("binding") and all(item["equivalent"] for item in comparisons) else "button"
        route = {"stamp_route_button": "button" if control == "stamp" else route, "rename_route_method": "method" if control == "rename" else route,
                 "ping_recording": "method" if control == "ping" else route, "external_route": "method" if control == "external" else route}.get(self.fault, route)
        if self.fault == "stamp_comparison" and control == "stamp":
            comparisons = comparisons[:1]
        if self.fault == "rename_comparison" and control == "rename":
            comparisons[0]["equivalent"] = True
        if self.fault == "marker_comparison" and control == "marker":
            comparisons = [{"equivalent": True, "differences": [], "sample": "plain"}]
        requires = ["external_process", "external_side_effects"] if control == "external" else []
        requires = {"external_no_side": ["external_process"], "external_no_process": ["external_side_effects"]}.get(self.fault, requires) if control == "external" else requires
        if self.fault == "stamp_requires" and control == "stamp":
            requires = ["external_process"]
        read_only = bool(arguments.get("declared_read_only")) and self.fault == "external_readonly" or (self.fault == "rename_readonly" and control == "rename")
        if self.fault == "external_leak" and control == "external":
            (self.user / "adapter_fixture_side.txt").write_text("x", encoding="utf-8")
        self.counter += 1
        self.replays += 1
        staging = ("staged-%d" if self.fault == "staging_id" else "stg-%016x") % self.counter
        self.staged[staging] = {"op": op, "route": route, "binding": arguments.get("binding", ""), "samples": samples, "control": control,
                                "method_args": arguments.get("method_args", {})}
        return self.start("addons_adapter_record", {
            "staging": staging, "addon": ID, "op": "other" if self.fault == "record_op" else op, "route": route, "equivalent": route == "method",
            "comparisons": comparisons, "requires": requires, "annotations": {"readOnlyHint": read_only, "destructiveHint": False, "idempotentHint": True},
            "samples": reports})

    # -- save ----------------------------------------------------------------------------------

    def write(self, relative, text, transaction):
        path = self.workspace / relative
        transaction.setdefault(relative, path.read_text(encoding="utf-8") if path.exists() else None)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8", newline="")

    def commit(self, transaction):
        self.counter += 1
        self.transactions[self.counter] = transaction
        return {"id": self.counter, "changed": ["res://" + path for path in transaction]}

    def tool_addons_adapter_save(self, arguments):
        staging = arguments.get("staging", "")
        if arguments.get("addon") != ID:
            return {"written": True} if self.fault == "save_unknown_addon" else refusal("not_found", "unknown add-on")
        if not re.fullmatch(r"stg-[0-9a-f]+", staging):
            return {"written": True} if self.fault == "save_bogus_ok" else refusal("bad_argument", "staging must be the stg-<hex> id")
        if staging not in self.staged:
            return {"written": True} if self.fault == "save_unknown_staging" else refusal("not_found", "no staged recording")
        if staging in self.saved and self.fault != "save_twice":
            return refusal("exists", "the adapter already has this op")
        self.saved.add(staging)
        staged = self.staged[staging]
        op, route = staged["op"], staged["route"]
        root = "rah/adapters/" + ID
        transaction, files = {}, []
        if not (self.workspace / root / ".gdignore").exists():
            self.write(root + "/.gdignore", "x" if self.fault == "gdignore" else "", transaction)
            files.append(root + "/.gdignore")
        for sample in staged["samples"]:
            recording = {"addon": ID, "op": op, "sample": sample["name"], "args": {} if self.fault == "recording_args" else sample["args"],
                         "outcome": {"log": {"errors": ["ERROR: noise"] if self.fault == "recording_log" else [], "warnings": []}}}
            if staged["binding"]:
                recording["method"] = {"binding": staged["binding"], "arguments": {} if self.fault == "recording_method_args" else
                                       {key: sample["args"].get(str(token).split(":", 1)[1]) for key, token in staged["method_args"].items()}}
            if self.fault == "save_path":
                recording["steps"] = [{"action": "press", "text": LEAK}]
            if (self.fault, op) in (("save_unix_home", "rename_status"), ("save_unix_mount", "stamp_note")):
                recording["steps"] = [{"action": "press", "text": HOME_LEAK if self.fault == "save_unix_home" else MOUNT_LEAK}]
            if staged["control"] == "rename":
                recording["outcome"]["history"] = {} if self.fault == "recording_history" else {SCENE: {"added": [UNDO], "count": 1, "unsaved": True}}
                if self.fault == "recording_save_failures":
                    recording["outcome"]["save_failures"] = [SCENE]
            self.write("%s/%s/%s.json" % (root, op, sample["name"]), json.dumps(recording, indent="\t"), transaction)
            files.append("%s/%s/%s.json" % (root, op, sample["name"]))
        self.ops[op] = {"route": route, "state": "unverified" if self.fault == "save_state" else "verified", "diff": {}, "binding": staged["binding"],
                        "samples": staged["samples"], "control": staged["control"], "polls": 0}
        lines = ["[rah]", "", "api=1", 'id="%s"' % ID, 'plugin_version="%s"' % self.plugin()["version"], "", "[op.%s]" % op,
                 'route="%s"' % ("button" if self.fault == "cfg_line" and route == "method" else route), 'binding="%s"' % staged["binding"]]
        if self.fault == "file_path":
            lines.append('note="%s"' % LEAK)
        self.write(root + "/adapter.cfg", "\n".join(lines) + "\n", transaction)
        files.append(root + "/adapter.cfg")
        if self.fault == "files_extra":
            (self.workspace / root / "stray.txt").write_text("x", encoding="utf-8")
        for other, row in self.ops.items():
            if other != op:
                self.pend(row, {"reason": "fingerprint_changed", "pins": []})  # The adapter.cfg every fingerprint holds changed.
        if route == "button" and self.fault != "no_list_changed":
            self.tools_changed = True
        tool = self.tool_name(op) if route == "button" else staged["binding"]
        if (self.fault == "save_tool_method" and route == "method") or (self.fault == "save_tool_button" and op == "rename_status"):
            tool = ID + "_other"
        shown = ["res://" + path for path in files]
        if op == "stamp_note" and self.fault == "save_files":
            shown.append("res://elsewhere/file.txt")
        if op == "stamp_note" and self.fault == "save_unwritten":
            shown.append("res://" + root + "/ghost.json")
        committed = self.commit(transaction)
        if op == "stamp_note" and self.fault == "save_transaction":
            committed["changed"] = committed["changed"][:-1]
        return {"written": not (op == "stamp_note" and self.fault == "save_written"), "target": "project", "root": "res://" + root, "op": op,
                "route": route, "files": shown, "shadowed": False, "state": self.ops[op]["state"], "tool": tool, "transaction": committed}

    # -- verify --------------------------------------------------------------------------------

    def tool_addons_adapter_verify(self, arguments):
        if arguments.get("addon") != ID:
            err = refusal("not_found", "unknown add-on", detail=LEAK) if self.fault == "verify_unknown_addon_path" else refusal("not_found", "unknown add-on")
            return self.start("addons_adapter_verify", {} if self.fault == "verify_unknown_addon" else err,
                              "done" if self.fault == "verify_unknown_addon" else "failed")
        op = arguments.get("op")
        if op is not None and op not in self.ops:
            err = refusal("not_found", "the adapter has no such op", detail=HOME_LEAK) if self.fault == "verify_unknown_op_path" else refusal("not_found", "the adapter has no such op")
            return self.start("addons_adapter_verify", {} if self.fault == "verify_unknown_op" else err,
                              "done" if self.fault == "verify_unknown_op" else "failed")
        self.replays += 1
        self.verdict(op, self.ops[op])
        report = {"op": op, "state": "verified" if self.fault == "verify_report" else self.ops[op]["state"]}
        if self.ops[op]["diff"]:
            report["diff"] = self.ops[op]["diff"]
        return self.start("addons_adapter_verify", {"addon": ID, "ops": [report], "replay": "done"})

    # -- calls of the adapter's tools ----------------------------------------------------------

    def gate(self, op, execute=None):
        """The refusal of a tool whose op is not verified, or None. Faults run the tool anyway (execute)."""
        row = self.ops.get(op)
        if row is None or row["state"] == "verified":
            return None
        if self.fault == "bump_race" and row["state"] in ("unverified", "verifying"):
            self.verdict(op, row)  # The background verification ends between the rows request and the call.
        pending = row["state"] in ("unverified", "verifying")
        code = "adapter_unverified" if pending else "adapter_mismatch"
        code = {"mismatch_code": "adapter_unverified" if not pending else code, "bump_refusal_code": "not_found" if pending else code}.get(self.fault, code)
        details = {"addon": ID, "op": op, "tool": self.tool_name(op), "state": row["state"],
                   "recommendation": "addons_adapter_verify" if pending else "addons_adapter_record"}
        if self.fault == "bump_details" and pending:
            details["recommendation"] = "addons_adapter_record"
        if row["diff"] and not (self.fault == "mismatch_details" and not pending):
            details["diff"] = row["diff"]
        if self.fault == "mismatch_path" and not pending:
            details["note"] = LEAK
        if execute is not None and ((self.fault == "bump_ran" and pending) or (self.fault == "mismatch_ran" and not pending)):
            execute()
        return refusal(code, "adapter op is not verified" if pending else "adapter op failed verification", **details)

    def tool_adapter_fixture_stamp_note(self, arguments):
        def execute():
            (self.workspace / "stamped.txt").write_text(self.plugin()["stamp"] + arguments["note"], encoding="utf-8", newline="")
        blocked = self.gate("stamp_note", execute)
        if blocked is not None:
            return blocked
        transaction = {}
        self.write("stamped.txt", self.plugin()["stamp"] + arguments["note"], transaction)
        result = {"value": True, "transaction": self.commit(transaction)}
        if self.fault == "stamp_call_value":
            result["value"] = False
            (self.workspace / "stamped.txt").unlink()
        if self.fault == "stamp_call_bytes":
            (self.workspace / "stamped.txt").write_text("v1:wrong", encoding="utf-8", newline="")
        if self.fault == "stamp_call_tx":
            result["transaction"]["changed"] = ["res://other.txt"]
        return result

    def press(self, op, control, fault):
        def execute():
            for path, text in self.output(control, "").items():
                (self.workspace / path).write_text(text, encoding="utf-8", newline="")
        blocked = self.gate(op, execute)
        if blocked is not None:
            return blocked
        transaction = {}
        for path, text in self.output(control, "").items():
            self.write(path, "other" if self.fault == fault and control == "ping" else text, transaction)
        changed = [] if self.fault == fault and control == "marker" else ["res://" + path for path in transaction]
        return {"changed": changed, "history": {}, "dialogs": [], "ui_restored": True, "transaction": self.commit(transaction)}

    def tool_adapter_fixture_emit_marker(self, arguments):
        return self.press("emit_marker", "marker", "marker_call")

    def tool_adapter_fixture_tool_menu_ping(self, arguments):
        return self.press("tool_menu_ping", "ping", "ping_call")

    def tool_adapter_fixture_rename_status(self, arguments):
        blocked = self.gate("rename_status")
        if blocked is not None:
            return blocked
        if self.unsaved and self.fault != "unsaved_allowed":
            return refusal("conflict", "the adapter would open a scene with unsaved changes",
                           reason="other" if self.fault == "unsaved_reason" else "unsaved_scene", scene=SCENE)
        if self.fault == "rename_save_failed":
            return refusal("save_failed", "a scene the adapter changed could not be saved", scenes=[SCENE])
        self.history = self.history[:self.position + 1]
        self.history.append({"name": "Other" if self.fault == "no_undo_step" else UNDO, "before": self.label, "after": arguments["title"]})
        self.position += 1
        if self.fault != "label_not_renamed":
            self.label = arguments["title"]
        transaction = {}
        if self.fault != "scene_unsaved":
            self.write("main.tscn", (self.workspace / "main.tscn").read_text(encoding="utf-8").replace('text = "initial"', 'text = "%s"' % self.label), transaction)
        self.unsaved = False
        dialog = {"class": "ConfirmationDialog", "title": "Confirm Rename", "text": "Apply status title?", "buttons": ["Cancel", "OK"],
                  "fields": [], "handler": 0}
        return {"changed": ["res://" + path for path in transaction],
                "history": {SCENE: {"added": ["Other"] if self.fault == "rename_history" else [UNDO], "count": 1, "unsaved": True}},
                "dialogs": [] if self.fault == "rename_dialog_call" else [dialog], "ui_restored": self.fault != "ui_not_restored",
                "transaction": self.commit(transaction) if transaction else None}

    # -- the editor's own tools ----------------------------------------------------------------

    def tool_scene_open(self, arguments):
        return {"path": arguments["path"]}

    def tool_scene_save(self, arguments):
        return {"path": arguments["path"], "save_warnings": []}

    def tool_node_set_property(self, arguments):
        self.history = self.history[:self.position + 1]
        self.history.append({"name": "Set text", "before": self.label, "after": arguments["value"]})
        self.position += 1
        self.label = arguments["value"]
        self.unsaved = not arguments.get("save", True)
        return {"path": SCENE}

    def tool_node_get_property(self, arguments):
        return {"value": self.label}

    def tool_editor_history(self, arguments):
        return {"actions": [item["name"] for item in self.history], "position": self.position, "unsaved": self.unsaved, "scene": SCENE,
                "global": {"actions": ["Leak"] if self.fault == "global_history" else [], "position": -1, "unsaved": False}, "selection": []}

    def tool_editor_undo(self, arguments):
        item = self.history[self.position]
        self.position = 0 if self.fault == "undo_leftover" else self.position - 1
        self.label = item["after"] if self.fault == "undo_label" else item["before"]
        if arguments.get("save", True):
            self.unsaved = False
            path = self.workspace / "main.tscn"
            path.write_text(path.read_text(encoding="utf-8").replace('text = "%s"' % item["after"], 'text = "%s"' % self.label), encoding="utf-8", newline="")
        return {"path": SCENE}

    def tool_transaction_revert(self, arguments):
        for relative, before in self.transactions[arguments["id"]].items():
            path = self.workspace / relative
            if before is None:
                if path.exists() and self.fault != "revert_leftover":
                    path.unlink()
            else:
                path.write_text(before, encoding="utf-8", newline="")
        return {"reverted": arguments["id"]}

    # -- shutdown ------------------------------------------------------------------------------

    def finish(self, replays):
        problems = ["sandbox session has errors or warnings"] if self.fault == "log_noise" else []
        if replays != self.replays:
            problems.append("the scenario expects %d replay editors, the model started %d" % (replays, self.replays))
        return (1 if self.fault == "exit_code" else 0, problems)

    def harness(self):
        return adapters_gate.AdapterHarness(self.project, self.workspace, self.request, self.listing, self.finish)


def exact(text):
    return re.escape(text)


# Each fault flips one rule of the fake, and the scenario must fail on it with exactly this message (a full match).
ADAPTER_FAULTS = {
    # The tools and the starting state.
    "no_adapter_api": exact("host_info lacks adapter API 1"),
    "tool_missing": exact("addons_adapter_record is missing from tools/list"),
    "save_readonly": exact("addons_adapter_save read-only annotation differs"),
    "contexts_live": exact("addons_adapter_verify contexts differ"),
    "record_not_long": exact("addons_adapter_record long-running flag differs"),
    "enabled_at_start": exact("fixture group missing or enabled at the start"),
    "adapters_early": exact("addons_list shows adapters before any exist"),
    "enable_jobs": exact("enabling an add-on without an adapter started adapter jobs"),
    # Draft.
    "draft_path": exact("addons_adapter_draft leaks a local path"),
    "draft_roots": exact("draft roots differ"),
    "draft_dock_root": exact("draft dock root differs"),
    "draft_menu_kind": exact("draft tool menu root differs"),
    "draft_no_input": exact("draft lacks the control NoteInput"),
    "draft_no_menu_item": exact("draft lacks the control Adapter Fixture Ping"),
    "draft_wrong_drive": exact("draft control StampButton differs"),
    "draft_bindable": exact("draft bindable tools differ"),
    "draft_refused": exact("draft refuses controls of the fixture"),
    "draft_total": exact("draft inventory totals differ"),
    "draft_step_keys": exact("draft step keys differ"),
    "draft_format": exact("draft format lacks adapter.cfg api 1"),
    "draft_paging": exact("draft paging differs"),
    "draft_unknown_addon": exact("refusal of addons_adapter_draft with an unknown add-on differs (expected not_found, got success)"),
    "draft_limit": exact("refusal of addons_adapter_draft with a zero limit differs (expected bad_argument, got success)"),
    "draft_writes": exact("draft changed the workspace"),
    # Jobs and recording of the method route.
    "job_no_id": exact("addons_adapter_record did not start a job"),
    "job_identity": exact("addons_adapter_record job identity differs"),
    "record_writes": exact("recording stamp_note changed the workspace"),
    "staging_id": exact("record staging id differs: stamp_note"),
    "record_op": exact("record names another operation: stamp_note"),
    "stamp_route_button": exact("stamp_note did not route to the method"),
    "stamp_comparison": exact("stamp_note sample comparisons differ"),
    "stamp_requires": exact("stamp_note derived capabilities differ"),
    "stamp_samples": exact("stamp_note sample reports differ"),
    # Saving it.
    "save_bogus_ok": exact("refusal of addons_adapter_save with a malformed staging id differs (expected bad_argument, got success)"),
    "save_unknown_staging": exact("refusal of addons_adapter_save with an unknown staging id differs (expected not_found, got success)"),
    "save_unknown_addon": exact("refusal of addons_adapter_save with an unknown add-on differs (expected not_found, got success)"),
    "save_written": exact("adapter save of stamp_note differs"),
    "save_state": exact("adapter save of stamp_note is not verified"),
    "save_files": exact("adapter save of stamp_note lists other files"),
    "save_unwritten": exact("adapter save of stamp_note did not write ghost.json"),
    "save_transaction": exact("adapter save of stamp_note is not one workspace transaction"),
    "save_tool_method": exact("stamp_note save names another tool"),
    "gdignore": exact("adapter folder is not hidden from the project"),
    "cfg_line": exact('adapter.cfg lacks route="method"'),
    "recording_args": exact("recording first args differ"),
    "recording_method_args": exact("recording first lost the method arguments"),
    "recording_log": exact("recording first captured replay log noise"),
    "save_twice": exact("refusal of addons_adapter_save of a saved staging id differs (expected exists, got success)"),
    "reenable_jobs": exact("re-enabling a verified adapter started jobs"),
    "source_differs": exact("adapter source differs"),
    "row_differs": exact("stamp_note adapter row differs"),
    "generated_lost": exact("the method route lost its generated tool"),
    "meta_missing": exact("stamp_note tool lacks the verified adapter metadata"),
    "stamp_call_value": exact("stamp_note call did not stamp"),
    "stamp_call_bytes": exact("stamp_note call bytes differ"),
    "stamp_call_tx": exact("stamp_note call transaction differs"),
    "revert_leftover": exact("reverting the stamp_note call left its output"),
    # The button route with its dialog and undo step.
    "rename_route_method": exact("rename_status did not route to the button"),
    "rename_comparison": exact("rename_status comparison differs"),
    "rename_difference": exact("rename_status undo difference differs"),
    "rename_readonly": exact("rename_status readOnlyHint differs"),
    "rename_dialog": exact("rename_status dialog report differs"),
    "rename_undo_check": exact("rename_status undo check differs"),
    "no_list_changed": exact("list_changed missing"),
    "recording_save_failures": exact("recording retitle reports scene save failures"),
    "recording_history": exact("recording retitle lost the undo step"),
    "save_tool_button": exact("adapter save of rename_status names another tool"),
    "settle_ops": exact("adapter ops after the rename_status save differ"),
    "settle_stamp": exact("adapter op stamp_note is mismatch after the rename_status save, not verified"),
    "button_not_replaced": exact("the button route did not replace the generated tool"),
    "method_lost_after": exact("the method route lost its generated tool after the button save"),
    "rename_schema": exact("rename_status schema differs"),
    "rename_descriptor": exact("rename_status descriptor is not the adapter's"),
    "rename_meta": exact("rename_status tool lacks the verified adapter metadata"),
    "unsaved_allowed": exact("refusal of adapter_fixture_rename_status with unsaved scene changes differs (expected conflict, got success)"),
    "unsaved_reason": exact("unsaved scene refusal differs"),
    "undo_leftover": exact("undoing the unsaved edit left it in the history"),
    "rename_save_failed": exact("adapter_fixture_rename_status failed (save_failed)"),
    "rename_history": exact("rename_status call history differs"),
    "rename_dialog_call": exact("rename_status call dialog differs"),
    "ui_not_restored": exact("rename_status call left the editor UI changed"),
    "label_not_renamed": exact("rename_status call did not rename the label"),
    "no_undo_step": exact("rename_status call did not add the add-on's undo step"),
    "global_history": exact("rename_status call touched the global history"),
    "scene_unsaved": exact("rename_status call did not save the scene"),
    "undo_label": exact("editor_undo did not restore the label"),
    # Pure button operations.
    "marker_comparison": exact("emit_marker recording differs"),
    "settle_marker": exact("adapter op rename_status is mismatch after the emit_marker save, not verified"),
    "ping_recording": exact("tool_menu_ping recording differs"),
    "settle_ping": exact("adapter op stamp_note is mismatch after the tool_menu_ping save, not verified"),
    "row_route": exact("adapter row of emit_marker differs"),
    "marker_call": exact("emit_marker call output differs"),
    "ping_call": exact("tool_menu_ping call output differs"),
    # Measured side effects.
    "external_no_side": exact("write_external did not measure its user-data write"),
    "external_no_process": exact("write_external did not measure its child process"),
    "external_readonly": exact("write_external kept its declared read-only hint"),
    "external_route": exact("write_external did not route to the button"),
    "no_user_path": exact("host_info lacks the user data path"),
    "external_leak": exact("the replay wrote the add-on's user data in this editor"),
    # The dialog nothing answers.
    "surprise_accepted": exact("addons_adapter_record job ended done, expected failed"),
    "surprise_code": exact("unknown dialog recording was not refused (bad_argument)"),
    "surprise_not_reported": exact("unknown dialog was not reported as unknown_dialog"),
    "surprise_unnamed": exact("unknown dialog report does not name the dialog"),
    "surprise_path": exact("unknown dialog report leaks a local path"),
    "surprise_dirty": exact("unknown dialog left the project changed"),
    "surprise_rows": exact("unknown dialog changed the adapter rows"),
    # The version bump.
    "v2_text": exact('the fixture add-on lacks its version 1 text: "marker-v1"'),
    "bump_callable": exact("op stamp_note stayed callable after the version bump (verified)"),
    "bump_refusal_code": exact("refusal of adapter_fixture_stamp_note after the version bump differs (expected adapter_unverified or adapter_mismatch, got not_found)"),
    "bump_details": exact("bump refusal of adapter_fixture_stamp_note differs"),
    "bump_ran": exact("a call ran against the new version before verification"),
    "no_mismatch": exact("op stamp_note did not report a mismatch (verified)"),
    "diff_missing": exact("op stamp_note mismatch lacks its structured diff"),
    "unchanged_mismatch": exact("unchanged op rename_status did not verify again"),
    "mismatch_code": exact("refusal of adapter_fixture_stamp_note after the settled version bump differs (expected adapter_mismatch, got adapter_unverified)"),
    "mismatch_path": exact("refusal of adapter_fixture_stamp_note after the settled version bump leaks a local path"),
    "mismatch_details": exact("adapter_mismatch refusal of adapter_fixture_stamp_note lacks its diff"),
    "mismatch_ran": exact("a disabled tool changed the project"),
    "verify_report": exact("explicit verification of stamp_note differs"),
    "verify_unknown_op": exact("verification of an unknown op: addons_adapter_verify job ended done, expected failed"),
    "verify_unknown_op_path": exact("verification of an unknown op leaks a local path"),
    "verify_unknown_addon": exact("verification of an unknown add-on: addons_adapter_verify job ended done, expected failed"),
    "verify_unknown_addon_path": exact("verification of an unknown add-on leaks a local path"),
    # What the adapter leaves behind, and the editor's shutdown.
    "files_extra": exact("saved adapter files differ"),
    "save_path": exact("adapter file emit_marker/plain.json carries a local path"),
    "save_unix_home": exact("adapter file rename_status/retitle.json carries a local path"),
    "save_unix_mount": exact("adapter file stamp_note/first.json carries a local path"),
    "file_path": exact("adapter file adapter.cfg carries a local path"),
    "exit_code": exact("launcher shutdown failed"),
    "log_noise": exact("sandbox session has errors or warnings"),
}


class AdapterScenarioTests(unittest.TestCase):
    def run_scenario(self, fault=None):
        with tempfile.TemporaryDirectory() as folder, patch.object(adapters_gate.time, "sleep"):
            fake = AdapterFake(Path(folder), fault)
            gates.adapters_scenario(fake.harness())
            return fake

    def test_scenario_passes(self):
        fake = self.run_scenario()
        # Only the two operations the version bump changed are disabled; the two it left alone verified again.
        self.assertEqual({op: row["state"] for op, row in fake.ops.items()},
                         {"stamp_note": "mismatch", "rename_status": "verified", "emit_marker": "mismatch", "tool_menu_ping": "verified"})
        self.assertEqual(fake.calls.count("addons_adapter_record"), 6)
        self.assertEqual(fake.calls.count("addons_adapter_verify"), 3)
        self.assertEqual(fake.label, "initial")

    def test_scenario_accepts_a_verification_that_ends_before_the_first_refusal(self):
        """The background verification may finish between two requests: the refusal is then adapter_mismatch, with its diff."""
        fake = self.run_scenario("bump_race")
        self.assertEqual({op: row["state"] for op, row in fake.ops.items()},
                         {"stamp_note": "mismatch", "rename_status": "verified", "emit_marker": "mismatch", "tool_menu_ping": "verified"})

    def test_unknown_dialog_refusal_rejects_unix_paths(self):
        with self.assertRaisesRegex(gates.AdapterFailure, r"^unknown dialog report leaks a local path$"):
            self.run_scenario("surprise_unix_path")

    def test_path_scanner_reads_home_folders_and_drive_mounts(self):
        for leak in (LEAK, HOME_LEAK, MOUNT_LEAK, "see " + HOME_LEAK + "/x.txt", {"k": [MOUNT_LEAK]}, {HOME_LEAK: 1}):
            with self.subTest(leak=leak):
                self.assertTrue(adapters_gate.adapters_has_path(leak))
        for clean in ("res://adapters/a/b.json", "user://x/y", "adapters/stamp_note/first.json", "a/b/c/d", {"path": "res://main.tscn"}, 3):
            with self.subTest(clean=clean):
                self.assertFalse(adapters_gate.adapters_has_path(clean))

    def failures(self):
        """The message each fault's scenario run fails with; a fault that does not fail the scenario is a test failure."""
        found = {}
        for fault in ADAPTER_FAULTS:
            with self.subTest(fault=fault):
                with self.assertRaises(gates.AdapterFailure) as raised:
                    self.run_scenario(fault)
                found[fault] = str(raised.exception)
        return found

    def test_each_fault_fails_its_own_check(self):
        """Every fault fails its own check, and no fault's message is another fault's: nothing hides behind a shared check."""
        found = self.failures()
        self.assertEqual(set(ADAPTER_FAULTS), set(found))
        for fault, message in found.items():
            with self.subTest(fault=fault):
                self.assertRegex(message, "^(?:" + ADAPTER_FAULTS[fault] + ")$")
                others = [other for other in ADAPTER_FAULTS if other != fault and re.fullmatch(ADAPTER_FAULTS[other], message)]
                self.assertEqual(others, [], "the message of " + fault + " also matches other faults' checks")


class AdapterLogTests(unittest.TestCase):
    """The editor logs of a finished session, with more replay editors than the 16 log names the launcher once reused."""

    COUNT = 17

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.logs = self.root / "workspaces" / "p" / "s" / "logs"
        self.logs.mkdir(parents=True)
        (self.logs / "sandbox-1.log").write_text("[ DONE ] first_scan_filesystem\nplain line\n", encoding="utf-8")
        for number in range(1, self.COUNT + 1):
            self.replay(number).write_text("Redot Engine\n", encoding="utf-8")
        self.launched(range(1, self.COUNT + 1))

    def replay(self, number):
        return self.logs / ("replay-%d.log" % number)

    def launcher_part(self, numbers, suffix="", sandbox=1):
        """One launcher's log section, with small synthetic job IDs in place of clock-based IDs."""
        lines = ["12:00:00 rah 0.1.0 session started", "12:00:00 sandbox generation 1 started (sandbox-%d.log)" % sandbox]
        for request, number in enumerate(numbers, 1):
            lines += ["12:00:01 replay %d run 1 of 1 started (replay-%d.log%s)" % (request, number, suffix),
                      "12:00:02 replay %d ended: done (exit code 0)" % request]
        lines.append("12:00:03 the sandbox exited on shutdown (exit code 0)")
        return "\n".join(lines) + "\n"

    def launched(self, numbers, suffix=""):
        (self.logs / "launcher.log").write_text(self.launcher_part(numbers, suffix), encoding="utf-8")

    def check(self, stderr=(), replays=COUNT):
        return adapters_gate.adapters_diagnostics(self.root, list(stderr), replays)

    def test_quiet_logs_that_match_the_recorded_starts_pass(self):
        self.assertEqual(self.check(["[rah] replay 17 ended: done (exit code 0)"]), [])
        self.launched(range(1, self.COUNT + 1), "; child processes refused")
        self.assertEqual(self.check(), [])

    def test_sandbox_log_and_stderr_must_be_there_and_quiet(self):
        log = self.logs / "sandbox-1.log"
        for line in ("ERROR: something", "WARNING: something", "SCRIPT ERROR: x", "Leaked instance: y", "ObjectDB instances leaked at exit"):
            log.write_text("fine\n" + line + "\n", encoding="utf-8")
            self.assertEqual(self.check(), ["sandbox session has errors or warnings"], line)
        log.write_text("fine\n", encoding="utf-8")
        self.assertEqual(self.check(["ERROR: from the launcher"]), ["sandbox session has errors or warnings"])
        self.assertEqual(self.check(["[rah] error: failed"]), ["sandbox session has errors or warnings"])
        log.write_bytes(b"")
        self.assertEqual(self.check(), ["sandbox log is empty"])
        extra = self.logs / "sandbox-2.log"
        extra.write_bytes(b"quiet")
        self.assertEqual(self.check(), ["expected only sandbox-1.log"])
        extra.unlink()
        log.unlink()
        self.assertEqual(self.check(), ["sandbox log missing"])

    def test_a_diagnostic_in_any_replay_log_fails(self):
        for number in (1, 2, self.COUNT):
            for line in ("ERROR: x", "\x1b[33mWARNING\x1b[0m: x", "SCRIPT ERROR: x", "Leaked instance: y", "ObjectDB instances leaked at exit"):
                with self.subTest(number=number, line=line):
                    self.replay(number).write_text("fine\n" + line + "\n", encoding="utf-8")
                    self.assertEqual(self.check(), ["replay-%d.log has errors or warnings" % number])
            self.replay(number).write_text("fine\n", encoding="utf-8")

    def test_an_empty_replay_log_fails(self):
        self.replay(1).write_text(" \n", encoding="utf-8")
        self.assertEqual(self.check(), ["replay-1.log is empty"])

    def test_missing_and_unexpected_replay_logs_fail(self):
        differ = ["replay editor logs differ from the starts the launcher recorded"]
        self.replay(1).rename(self.replay(self.COUNT + 1))  # The number of logs stays right.
        self.assertEqual(self.check(), differ)
        self.replay(self.COUNT + 1).unlink()
        self.assertEqual(self.check(), differ)
        self.replay(1).write_text("fine\n", encoding="utf-8")
        other = self.root / "workspaces" / "p" / "other" / "logs"
        other.mkdir(parents=True)
        (other / "replay-1.log").write_text("fine\n", encoding="utf-8")
        self.assertEqual(self.check(), differ)

    def test_reused_log_names_fail(self):
        """The old launcher: 16 names from replay-0.log, so the 17th editor overwrote the log of the first."""
        self.replay(self.COUNT).unlink()
        self.replay(self.COUNT - 1).rename(self.replay(0))
        self.launched([number % 16 for number in range(self.COUNT)])
        self.assertEqual(self.check(), ["replay editor starts do not name replay-1.log onwards in order"])
        # One name recorded twice, with a log for every name.
        self.replay(0).unlink()
        self.launched([*range(1, self.COUNT), 1])
        self.replay(self.COUNT - 1).write_text("fine\n", encoding="utf-8")
        self.assertEqual(self.check(), ["replay editor starts do not name replay-1.log onwards in order"])

    def test_incomplete_and_failed_replays_fail_even_with_clean_editor_logs(self):
        log = self.logs / "launcher.log"
        text = log.read_text(encoding="utf-8")
        for outcome in ("", "replay 2 ended: done (exit code 0)", "replay 1 ended: crashed (exit code 1)"):
            with self.subTest(outcome=outcome):
                log.write_text(text.replace("replay 1 ended: done (exit code 0)", outcome), encoding="utf-8")
                self.assertEqual(self.check(), ["replay requests did not all finish cleanly in launch order"])

    def test_the_number_of_starts_must_be_the_expected_one(self):
        for replays in (self.COUNT - 1, self.COUNT + 1):
            with self.subTest(replays=replays):
                self.assertEqual(self.check(replays=replays), ["launcher recorded 17 replay editor starts, expected %d" % replays])

    def test_only_complete_extra_version_scans_are_allowed(self):
        self.replay(17).unlink()
        for n in range(16, 30):
            with self.subTest(n=n):
                self.replay(n).write_text("clean\n", encoding="utf-8")
                self.launched(range(1, n + 1))
                self.assertEqual(self.check() == [], n in (17, 21, 25))
        self.assertTrue(self.check(replays=2))

    def test_a_sandbox_restart_or_unclean_shutdown_fails(self):
        log = self.logs / "launcher.log"
        text = log.read_text(encoding="utf-8")
        for change in ("", "12:00:03 the sandbox exited on shutdown (exit code 1)",
                       "12:00:03 sandbox generation 2 started (sandbox-2.log)\n" + text.splitlines()[-1]):
            with self.subTest(change=change):
                log.write_text(text.replace(text.splitlines()[-1], change), encoding="utf-8")
                self.assertTrue(self.check())

    def test_a_missing_or_second_launcher_log_fails(self):
        second = self.root / "launcher.log"
        shutil.copy(self.logs / "launcher.log", second)
        self.assertEqual(self.check(), ["expected one launcher log, found 2"])
        second.unlink()
        (self.logs / "launcher.log").unlink()
        self.assertEqual(self.check(), ["expected one launcher log, found 0"])

    def upgraded(self):
        """A supervised upgrade: the first launcher ran two replays, the second one ran the third as its own job 1."""
        for number in range(4, self.COUNT + 1):
            self.replay(number).unlink()
        return self.launcher_part([1, 2]), self.launcher_part([3], sandbox=2)

    def check_upgrade(self, text, replays=(2, 1)):
        (self.logs / "launcher.log").write_text(text, encoding="utf-8")
        return adapters_gate.adapters_replay_diagnostics(self.root, replays)

    def test_two_launchers_of_one_session_pass(self):
        first, second = self.upgraded()
        self.assertEqual(self.check_upgrade(first + second), [])
        # Job IDs belong to their launcher, so they may also continue.
        self.assertEqual(self.check_upgrade(first + second.replace(" replay 1 ", " replay 3 ")), [])

    def test_two_launchers_must_be_expected_and_run_every_replay(self):
        first, second = self.upgraded()
        self.assertIn("expected one sandbox start", self.check_upgrade(first + second, 3))
        self.assertEqual(self.check_upgrade(first + second, (2, 1, 0)),
                         ["expected 3 launcher processes with one sandbox start each"])
        for counts in ((1, 2), (3, 0), (2, 2)):
            self.assertEqual(self.check_upgrade(first + second, counts), ["replay counts differ by launcher"])

    def test_each_launcher_must_start_finish_its_replays_and_shut_down(self):
        first, second = self.upgraded()
        starts = "expected 2 launcher processes with one sandbox start each"
        shutdown = "sandbox did not shut down cleanly"
        replays = "replay requests did not all finish cleanly in launch order"
        header, body = second.split("\n", 1)
        restart = "12:00:00 sandbox generation 2 started (sandbox-3.log)\n"
        leave = "12:00:03 the sandbox exited on shutdown (exit code 0)\n"
        end = "12:00:02 replay 2 ended: done (exit code 0)\n"
        cases = {
            "one process restarted its sandbox": (first + body, [starts, shutdown]),
            "sandbox restart": (first + header + "\n" + restart + body, [starts]),
            "later generation": (first + second.replace("generation 1", "generation 2"), [starts]),
            "sandbox log reused": (first + second.replace("sandbox-2.log", "sandbox-1.log"), [starts]),
            "lines before the first process": (restart + first + second, [starts]),
            "no first shutdown": (first.replace(leave, "") + second, [shutdown]),
            "failed first shutdown": (first.replace(leave, leave.replace("code 0", "code 1")) + second, [shutdown]),
            "both shutdowns in the second process": (first.replace(leave, "") + second + leave, [shutdown]),
            # The whole log still lists the ends of jobs 1, 2 and 1 in order.
            "end recorded by the other process": (first.replace(end, "") + header + "\n" + end + body, [replays]),
            "unfinished last replay": (first + second.replace("12:00:02 replay 1 ended: done (exit code 0)\n", ""), [replays]),
            "end of another job": (first + second.replace("replay 1 ended", "replay 3 ended"), [replays]),
            "replay log reused": (first + second.replace("replay-3.log", "replay-1.log"),
                                  ["replay editor starts do not name replay-1.log onwards in order",
                                   "replay editor logs differ from the starts the launcher recorded"]),
        }
        for name, (text, expected) in cases.items():
            with self.subTest(name):
                self.assertEqual(self.check_upgrade(text), expected)


class AdapterHelpersTests(unittest.TestCase):
    def test_version_two_mutation_matches_the_fixture_exactly_once(self):
        for name, old, new in gates.ADAPTER_V2:
            source = (FIXTURE / "addons" / ID / name).read_text(encoding="utf-8")
            self.assertEqual(source.count(old), 1, old)
            self.assertEqual(source.count(new), 0, new)

    def test_fixture_surface_matches_the_gate_constants(self):
        source = (FIXTURE / "addons" / ID / "plugin.gd").read_text(encoding="utf-8")
        for name in ("NoteInput", "StampButton", "RenameButton", "ExternalButton", "UnknownDialogButton", "WriteOnlyViaButton",
                     "ConfirmRenameDialog", "SurpriseDialog"):
            self.assertIn('"%s"' % name, source)
        self.assertIn('TOOL_MENU_ITEM: String = "Adapter Fixture Ping"', source)
        self.assertIn('RENAME_ACTION: String = "%s"' % gates.ADAPTER_UNDO_ACTION, source)
        self.assertEqual({path for path, _cls, _drive in CONTROLS}, {key[1] for key in gates.ADAPTER_CONTROLS if key[0] == gates.ADAPTER_DOCK})
        manifest = (FIXTURE / "addons" / ID / "rah_tools.cfg").read_text(encoding="utf-8")
        for tool in ("stamp_note", "rename_status"):
            self.assertIn("[tool.%s]" % tool, manifest)

    def test_step_keys_match_the_native_table(self):
        source = (REPO / "engine" / "modules" / "rah" / "rah_adapters.cpp").read_text(encoding="utf-8")
        table = re.search(r"const char \*STEP_KEYS\[\] = \{([^}]*)\}", source).group(1)
        self.assertEqual(re.findall(r'"([a-z_]+)"', table), gates.ADAPTER_STEP_KEYS)

    def test_core_tool_flags_match_the_native_descriptors(self):
        source = (REPO / "engine" / "modules" / "rah" / "rah_adapters.cpp").read_text(encoding="utf-8")
        for name in gates.ADAPTER_CORE:
            self.assertIn('["name"] = "%s"' % name, source)
        self.assertEqual(source.count('["long_running"] = true'), 2)

    def test_gate_records_one_result_and_skips_missing_binaries(self):
        with tempfile.TemporaryDirectory() as folder, patch.object(gates, "record") as record:
            gates.gate_adapters(SimpleNamespace(work=Path(folder)), Path(folder))
        record.assert_called_once_with("adapters", False, "required adapter binary missing")

    def test_gate_reports_every_problem_once(self):
        with tempfile.TemporaryDirectory() as folder:
            work = Path(folder)
            (work / "rah").mkdir()
            for name in (gates.EDITOR_EXE, "rah.exe"):
                (work / "rah" / name).write_bytes(b"")
            with patch.object(adapters_gate, "adapters_case", return_value=["first", "second", "first"]) as case, patch.object(gates, "record") as record:
                gates.gate_adapters(SimpleNamespace(work=work), work)
            case.assert_called_once()
            self.assertEqual(record.call_args.args, ("adapters", False, "first; second"))
            with patch.object(adapters_gate, "adapters_case", side_effect=[[], ["old recording rejected"]]) as case, patch.object(gates, "record") as record:
                gates.gate_adapters(SimpleNamespace(work=work), work)
            self.assertIs(case.call_args.args[2], adapters_gate.frozen_api_1)
            record.assert_called_once_with("adapters", False, "old recording rejected")
            with patch.object(adapters_gate, "adapters_case", return_value=[]), patch.object(gates, "record") as record:
                gates.gate_adapters(SimpleNamespace(work=work), work)
            self.assertEqual(record.call_args.args[:2], ("adapters", True))

    def test_module_patching_reaches_the_adapters_gate(self):
        sentinel = Mock()
        with patch.object(gates, "protocol_snapshot", sentinel):
            self.assertIs(adapters_gate.protocol_snapshot, sentinel)
        self.assertIsNot(adapters_gate.protocol_snapshot, sentinel)
        self.assertIn(adapters_gate, gates._SUBMODULES)

    def test_case_reports_a_failed_setup_without_leaking_text(self):
        with tempfile.TemporaryDirectory() as folder, patch.object(adapters_gate, "start_client", side_effect=OSError("C:" + "\\secret\\place")):
            problems = adapters_gate.adapters_case(SimpleNamespace(work=Path(folder)), Path(folder))
        self.assertEqual(len(problems), 1)
        self.assertRegex(problems[0], r"^setup operation failed: OSError at \w+\.py:\d+$")
        self.assertNotIn("secret", problems[0])

    def test_case_closes_the_client_and_checks_the_source_copy(self):
        client = Mock()
        client.close.return_value = 0
        client.stderr = []
        with tempfile.TemporaryDirectory() as folder, \
                patch.object(adapters_gate, "start_client", return_value=client), patch.object(adapters_gate, "initialize", return_value={"result": {}}), \
                patch.object(adapters_gate, "addons_request", return_value={"result": {"structuredContent": {"ready": False}}}):
            problems = adapters_gate.adapters_case(SimpleNamespace(work=Path(folder)), Path(folder))
        self.assertEqual(problems, ["sandbox not ready"])
        client.close.assert_called_once()

    def test_rah_json_rejects_nested_duplicate_keys(self):
        import os
        import shutil
        import subprocess
        import rah_build

        program = r'''
#include "rah_json.h"
#include <cstdio>
#include <string>
int main() {
    auto top_dup = rah_json::parse("{\"a\":1,\"a\":2}");
    if (!top_dup.valid || !top_dup.duplicate_fields) return 1;
    auto nested_dup = rah_json::parse("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"x\":1,\"x\":2}}");
    if (!nested_dup.valid || !nested_dup.duplicate_fields) return 2;
    auto array_dup = rah_json::parse("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[{\"k\":1,\"k\":2}]}");
    if (!array_dup.valid || !array_dup.duplicate_fields) return 3;
    auto sibling_ok = rah_json::parse("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":[{\"k\":1},{\"k\":2}]}");
    if (!sibling_ok.valid || sibling_ok.duplicate_fields) return 4;
    auto clean_ok = rah_json::parse("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"ok\":true}}");
    if (!clean_ok.valid || clean_ok.duplicate_fields) return 5;
    std::string ok_deep = "{\"a\":" + std::string(127, '[') + "1" + std::string(127, ']') + "}";
    auto within_depth = rah_json::parse(ok_deep);
    if (!within_depth.valid || within_depth.duplicate_fields) return 6;
    std::string too_deep = "{\"a\":" + std::string(128, '[') + "1" + std::string(128, ']') + "}";
    auto over_depth = rah_json::parse(too_deep);
    if (over_depth.valid) return 7;
    std::string deep140 = "{\"a\":" + std::string(140, '[') + "1" + std::string(140, ']') + "}";
    if (rah_json::parse(deep140).valid) return 8;
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            src = root / "test_json.cpp"
            exe = root / ("test_json.exe" if os.name == "nt" else "test_json")
            src.write_text(program, encoding="utf-8")
            launcher_dir = REPO / "launcher"
            if os.name == "nt":
                cfg_path = REPO / "tools" / "build.local.ini"
                if not cfg_path.exists():
                    self.skipTest("no local MSVC build config")
                env = rah_build.msvc_env(rah_build.Config(cfg_path))
                cl = shutil.which("cl", path=env["PATH"])
                if not cl:
                    self.skipTest("cl.exe not available")
                comp = subprocess.run(
                    [cl, "/nologo", "/EHsc", "/std:c++17", "/W4", "/WX", f"/I{launcher_dir}",
                     f"/Fo{root}\\", f"/Fe{exe}", str(src)],
                    env=env, capture_output=True, text=True,
                )
            else:
                cxx = shutil.which("c++") or shutil.which("clang++") or shutil.which("g++")
                if not cxx:
                    self.skipTest("no C++ compiler available")
                comp = subprocess.run([cxx, "-std=c++17", f"-I{launcher_dir}", str(src), "-o", str(exe)],
                                      capture_output=True, text=True)
            self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"rah_json check failed at case {run.returncode}")

    def test_adapters_gate_names_no_local_path_or_user(self):
        for path in (REPO / "tools" / "gates" / "adapters.py", Path(__file__)):
            source = path.read_text(encoding="utf-8")
            self.assertIsNone(re.search(r"(?<![A-Za-z])[A-Za-z]:[\\/]", source), path.name)
            for folder in ("Us" + "ers", "ho" + "me"):
                self.assertNotIn("/" + folder + "/", source)


if __name__ == "__main__":
    unittest.main()
