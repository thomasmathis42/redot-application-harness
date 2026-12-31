"""Adapters (M6d) gate: verified adapters for an add-on's editor buttons, recorded and replayed end to end.

One RAH editor and launcher work on a disposable copy of tests/fixtures/adapters (the add-on `adapter_fixture`, version
1.0). The scenario drafts the add-on's controls, records its operations in the launcher's replay sandbox, saves them as an
adapter, calls the verified tools and then bumps the add-on to version 2 to see the adapter notice the change:

  draft          the dock controls, the tool menu item and the bindable manifest tools, host_info.adapter_api
  stamp_note     a button that does what its bound method does: routed to the method, called, same bytes
  rename_status  a button that records an undo action its method does not: routed to the button, dialog answered,
                 one undo step, editor_undo puts the label back
  emit_marker, tool_menu_ping
                 pure button operations without a method
  write_external measured side effects: a user-data write and a child process derive the requirements
  trigger_surprise
                 a dialog nothing answers: refused as unknown_dialog and nothing is left behind
  version bump   version 2 changes what three operations write; their tools are disabled before any call can use them,
                 verification reports a structured mismatch, and calls refuse as adapter_mismatch
  hygiene        no saved adapter file carries a local path. The sandbox and every replay editor must leave clean logs.

The scenario takes an `AdapterHarness`, so tests/tools/test_adapters_gate.py can drive it with a stateful fake and break
one rule at a time.
"""

from __future__ import annotations

from pathlib import Path
import json
import re
import shutil
import time
import traceback

import rah_build  # noqa: E402

from .addons import AddonsFailure, addons_listing, addons_request
from .common import EDITOR_EXE, REPO, canonical, fresh_fixture, initialize, record, start_client
from .protocol import protocol_error_code, protocol_error_details, protocol_has_path, protocol_snapshot

ADAPTER_ID = "adapter_fixture"
ADAPTER_DOCK = "dock:Adapter Fixture"
ADAPTER_MENU = "tool_menu"
ADAPTER_SCENE = "res://main.tscn"
ADAPTER_ROOT = "res://rah/adapters/adapter_fixture"
ADAPTER_STEP_KEYS = ["action", "target", "item", "value", "submit", "index", "text", "column", "frames", "until",
                     "timeout_frames", "timeout_s"]
ADAPTER_UNDO_ACTION = "Adapter Fixture Rename"
# name -> (readOnlyHint, long running): the four core tools of M6D-D15. All of them are sandbox tools, never live ones.
ADAPTER_CORE = {
    "addons_adapter_draft": (True, False),
    "addons_adapter_record": (True, True),
    "addons_adapter_save": (False, False),
    "addons_adapter_verify": (True, True),
}
# What the fixture's dock and tool menu offer a recording (control path -> class, drive).
ADAPTER_CONTROLS = {
    (ADAPTER_DOCK, "NoteInput"): ("LineEdit", "set"),
    (ADAPTER_DOCK, "StampButton"): ("Button", "press"),
    (ADAPTER_DOCK, "RenameButton"): ("Button", "press"),
    (ADAPTER_DOCK, "ExternalButton"): ("Button", "press"),
    (ADAPTER_DOCK, "UnknownDialogButton"): ("Button", "press"),
    (ADAPTER_DOCK, "WriteOnlyViaButton"): ("Button", "press"),
    (ADAPTER_MENU, "Adapter Fixture Ping"): ("PopupMenu", "menu"),
}
ADAPTER_PENDING = ("unverified", "verifying")
ADAPTER_FILES = {
    ".gdignore", "adapter.cfg", "stamp_note/first.json", "stamp_note/second.json", "rename_status/retitle.json",
    "emit_marker/plain.json", "tool_menu_ping/plain.json",
}
# The three exact text replacements that turn the fixture add-on into version 2 (tests/fixtures/adapters/README.md).
ADAPTER_V2 = (
    ("plugin.cfg", 'version="1.0"', 'version="2.0"'),
    ("plugin.gd", 'const STAMP_PREFIX: String = "v1:"', 'const STAMP_PREFIX: String = "v2:"'),
    ("plugin.gd", 'const MARKER_TEXT: String = "marker-v1"', 'const MARKER_TEXT: String = "marker-v2"'),
)
# Home folders and drive mounts of other systems, as RAHSideEffects::contains_local_path reads them (the character classes
# keep this line clear of the patterns it looks for): a Users folder, a home folder, a /c/-style mount.
ADAPTER_UNIX_PATH = re.compile(r"(?<!\w)Use[r]s[\\/]|(?<![\w/:.])/(?:hom[e]/|[a-z]/)")
JOB_SECONDS = 900  # One record or verify job: a replay editor starts, runs every sample and exits.
# Replay editors a passing scenario starts: one per record or verify job that replays (every operation here has "reset"
# isolation). A save rewrites adapter.cfg, which every fingerprint holds, so it verifies the operations saved before it again.
ADAPTER_REPLAYS = 6 + (0 + 1 + 2 + 3) + 4 + 1  # Recordings, saves of the four operations, version bump, explicit verification.
ADAPTER_API_1_REPLAYS = 2  # Enabling the add-on verifies its two frozen operations.
ADAPTER_REPLAY_START = re.compile(
    r"(?m)^[\d:]{8} replay (\d+) run 1 of 1 started \((replay-\d+\.log)(?:; child processes refused)?\)$")


class AdapterFailure(RuntimeError):
    """Fixed diagnostics only; server and process text must never reach reports."""


def adapters_require(ok, label: str) -> None:
    if not ok:
        raise AdapterFailure(label)


def adapters_has_path(value) -> bool:
    """A host path in any key or string: protocol_has_path (drives, shares) plus Unix home folders and drive mounts."""
    if protocol_has_path(value):
        return True
    if isinstance(value, dict):
        return any(adapters_has_path(key) or adapters_has_path(item) for key, item in value.items())
    if isinstance(value, list):
        return any(adapters_has_path(item) for item in value)
    return isinstance(value, str) and bool(ADAPTER_UNIX_PATH.search(value))


class AdapterHarness:
    """What the scenario needs from the editor; the real harness and the test fake both fill it in."""

    def __init__(self, project: Path, workspace: Path, request, listing, finish):
        self.project = project  # The fixture copy the sandbox was started on (never written).
        self.workspace = workspace  # The sandbox's own copy of it (the gate's disposable workspace).
        self.request = request  # request(name, arguments, changed=False) -> the tools/call result (isError, structuredContent...).
        self.listing = listing  # listing() -> {tool name: descriptor} from tools/list.
        self.finish = finish  # finish(replay editors expected) -> (launcher exit code, [fixed problems of the editor logs]).


def adapters_code(result: dict) -> str:
    code = protocol_error_code(result)
    return re.sub(r"[^a-z_]", "", str(code))[:40] if code else "no code"


class AdapterRun:
    """One scenario: the helpers every check uses, and the phases in the order they run."""

    def __init__(self, harness: AdapterHarness):
        self.h = harness
        self.workspace = harness.workspace
        self.staging: dict[str, str] = {}

    # -- calls ------------------------------------------------------------------------------------

    def call(self, name: str, args: dict | None = None, *, changed: bool = False, info: bool = False) -> dict:
        result = self.h.request(name, args or {}, changed=changed)
        adapters_require(result.get("isError") is not True, "%s failed (%s)" % (name, adapters_code(result)))
        data = result.get("structuredContent")
        adapters_require(isinstance(data, dict), name + " lacks a structured result")
        adapters_require(not protocol_has_path(result, info), name + " leaks a local path")
        return data

    def refusal(self, name: str, args: dict, codes, what: str) -> tuple[str, dict]:
        """A refused call: its error code (one of codes) and details, with the reply checked for local paths."""
        expected = (codes,) if isinstance(codes, str) else tuple(codes)
        result = self.h.request(name, args, changed=False)
        refused = result.get("isError") is True
        adapters_require(refused and protocol_error_code(result) in expected,
                         "refusal of %s %s differs (expected %s, got %s)" % (name, what, " or ".join(expected), adapters_code(result) if refused else "success"))
        adapters_require(not adapters_has_path(result), "refusal of %s %s leaks a local path" % (name, what))
        return protocol_error_code(result), protocol_error_details(result)

    def refused(self, name: str, args: dict, code: str, what: str) -> dict:
        return self.refusal(name, args, code, what)[1]

    def job(self, name: str, args: dict, state: str = "done"):
        """Start a long-running core tool, wait for its job, and return (final status, job_result's tools/call result)."""
        job = self.call(name, args).get("job")
        adapters_require(isinstance(job, str) and bool(job), name + " did not start a job")
        deadline = time.monotonic() + JOB_SECONDS
        while True:
            status = self.call("job_status", {"job": job})
            adapters_require(status.get("job") == job and status.get("tool") == name, name + " job identity differs")
            if status.get("state") != "running":
                break
            adapters_require(time.monotonic() < deadline, name + " job deadline exceeded")
            time.sleep(0.2)
        adapters_require(status.get("state") == state, "%s job ended %s, expected %s" % (name, str(status.get("state"))[:16], state))
        return status, self.h.request("job_result", {"job": job})

    def done(self, name: str, args: dict) -> dict:
        _status, result = self.job(name, args)
        adapters_require(result.get("isError") is not True and isinstance(result.get("structuredContent"), dict),
                         "%s result differs (%s)" % (name, adapters_code(result)))
        adapters_require(not adapters_has_path(result), name + " result leaks a local path")
        return result["structuredContent"]

    def group(self) -> dict | None:
        rows = [row for row in self.call("addons_list").get("value", []) if isinstance(row, dict) and row.get("id") == ADAPTER_ID]
        adapters_require(len(rows) <= 1, "add-on groups duplicate the fixture")
        return rows[0] if rows else None

    def rows(self) -> dict:
        group = self.group()
        adapters_require(group is not None, "fixture group missing from addons_list")
        adapters_require(isinstance(group.get("adapters"), dict) and isinstance(group["adapters"].get("ops"), list),
                         "addons_list lacks the adapter rows")
        return {row.get("op"): row for row in group["adapters"]["ops"]}

    def settle(self, label: str) -> dict:
        """Background verification of every op whose fingerprint changed ends; the rows then name each op's state."""
        deadline = time.monotonic() + JOB_SECONDS
        while True:
            rows = self.rows()
            if not any(row.get("state") in ADAPTER_PENDING for row in rows.values()):
                return rows
            adapters_require(time.monotonic() < deadline, "adapter verification after %s did not finish" % label)
            time.sleep(1.0)

    def verified(self, label: str, ops: set[str]) -> dict:
        rows = self.settle(label)
        adapters_require(set(rows) == ops, "adapter ops after %s differ" % label)
        for op in sorted(ops):
            adapters_require(rows[op].get("state") == "verified", "adapter op %s is %s after %s, not verified" % (op, str(rows[op].get("state"))[:16], label))
        return rows

    def revert(self, called: dict, label: str, relative: str) -> None:
        """Take a call back through its transaction, as an agent would: the output is gone and the workspace is as it was."""
        transaction = called.get("transaction")
        adapters_require(isinstance(transaction, dict) and isinstance(transaction.get("id"), int), "%s call has no transaction to revert" % label)
        self.call("transaction_revert", {"id": transaction["id"]})
        adapters_require(not self.exists(relative), "reverting the %s call left its output" % label)

    def text(self, relative: str) -> str:
        return (self.workspace / relative).read_text(encoding="utf-8", errors="replace")

    def exists(self, relative: str) -> bool:
        return (self.workspace / relative).is_file()

    def tool(self, name: str) -> dict:
        descriptor = self.h.listing().get(name)
        adapters_require(isinstance(descriptor, dict), name + " is missing from tools/list")
        return descriptor

    def meta(self, name: str) -> dict:
        return self.tool(name).get("_meta", {}).get("rah/adapter", {})

    # -- the cycle every operation shares ---------------------------------------------------------

    def record(self, op: str, arguments: dict) -> dict:
        before = protocol_snapshot(self.workspace)
        result = self.done("addons_adapter_record", {"addon": ADAPTER_ID, "op": op, **arguments})
        adapters_require(protocol_snapshot(self.workspace) == before, "recording %s changed the workspace" % op)
        adapters_require(re.fullmatch(r"stg-[0-9a-f]+", str(result.get("staging"))) is not None, "record staging id differs: " + op)
        adapters_require(result.get("addon") == ADAPTER_ID and result.get("op") == op, "record names another operation: " + op)
        self.staging[op] = result["staging"]
        return result

    def save(self, op: str, route: str) -> dict:
        saved = self.call("addons_adapter_save", {"addon": ADAPTER_ID, "staging": self.staging[op]}, changed=route == "button")
        tool = ADAPTER_ID + "_" + op if route == "button" else saved.get("tool")
        adapters_require(saved.get("written") is True and saved.get("target") == "project" and saved.get("root") == ADAPTER_ROOT
                         and saved.get("op") == op and saved.get("route") == route, "adapter save of %s differs" % op)
        adapters_require(saved.get("state") == "verified" and saved.get("shadowed") is False, "adapter save of %s is not verified" % op)
        adapters_require(isinstance(tool, str) and saved.get("tool") == tool, "adapter save of %s names another tool" % op)
        files = saved.get("files")
        adapters_require(isinstance(files, list) and all(isinstance(f, str) and f.startswith(ADAPTER_ROOT + "/") for f in files)
                         and any(f == ADAPTER_ROOT + "/adapter.cfg" for f in files), "adapter save of %s lists other files" % op)
        for path in files:
            adapters_require(self.exists(path.removeprefix("res://")), "adapter save of %s did not write %s" % (op, path.removeprefix(ADAPTER_ROOT + "/")))
        transaction = saved.get("transaction")
        adapters_require(isinstance(transaction, dict) and set(transaction.get("changed", [])) == set(files),
                         "adapter save of %s is not one workspace transaction" % op)
        return saved

    def recorded(self, op: str, sample: str) -> dict:
        path = "rah/adapters/%s/%s/%s.json" % (ADAPTER_ID, op, sample)
        adapters_require(self.exists(path), "recording %s/%s was not written" % (op, sample))
        return json.loads(self.text(path))

    # -- phases -----------------------------------------------------------------------------------

    def surface(self) -> None:
        info = self.call("host_info", info=True)
        adapters_require(info.get("adapter_api") == 1, "host_info lacks adapter API 1")
        tools = self.h.listing()
        for name, (read_only, long_running) in ADAPTER_CORE.items():
            descriptor = tools.get(name)
            adapters_require(isinstance(descriptor, dict), name + " is missing from tools/list")
            adapters_require(descriptor.get("annotations", {}).get("readOnlyHint") is read_only, name + " read-only annotation differs")
            meta = descriptor.get("_meta", {})
            adapters_require(meta.get("rah/contexts") == ["data", "gpu"], name + " contexts differ")
            adapters_require(meta.get("rah/long_running") is long_running, name + " long-running flag differs")
        group = self.group()
        adapters_require(group is not None and group.get("enabled") is False, "fixture group missing or enabled at the start")
        adapters_require("adapters" not in group, "addons_list shows adapters before any exist")
        enabled = self.call("addons_enable", {"addons": [ADAPTER_ID]}, changed=True)
        adapters_require("adapter_jobs" not in enabled, "enabling an add-on without an adapter started adapter jobs")

    def draft(self) -> None:
        before = protocol_snapshot(self.workspace)
        draft = self.call("addons_adapter_draft", {"addon": ADAPTER_ID})
        roots = {row.get("id"): row for row in draft.get("roots", []) if isinstance(row, dict)}
        adapters_require(set(roots) == {ADAPTER_DOCK, ADAPTER_MENU}, "draft roots differ")
        adapters_require(roots[ADAPTER_DOCK].get("kind") == "dock" and roots[ADAPTER_DOCK].get("title") == "Adapter Fixture",
                         "draft dock root differs")
        adapters_require(roots[ADAPTER_MENU].get("kind") == "tool_menu", "draft tool menu root differs")
        controls = {}
        for row in draft.get("controls", []):
            locator = row.get("locator", {}) if isinstance(row, dict) else {}
            controls[(locator.get("root"), locator.get("path"))] = (locator.get("class"), row.get("drive"))
        for (root, path), expected in ADAPTER_CONTROLS.items():
            adapters_require((root, path) in controls, "draft lacks the control " + path)
            adapters_require(controls[(root, path)] == expected, "draft control %s differs" % path)
        adapters_require(sorted(draft.get("bindable_tools", [])) == [ADAPTER_ID + "_rename_status", ADAPTER_ID + "_stamp_note"],
                         "draft bindable tools differ")
        adapters_require(draft.get("refused") == [], "draft refuses controls of the fixture")
        adapters_require(draft.get("total") == len(draft.get("controls", [])) and draft.get("truncated") is False
                         and draft.get("addon") == ADAPTER_ID, "draft inventory totals differ")
        adapters_require(draft.get("step_keys") == ADAPTER_STEP_KEYS, "draft step keys differ")
        adapters_require("[rah]" in str(draft.get("format")) and "api=1" in str(draft.get("format")), "draft format lacks adapter.cfg api 1")
        page = self.call("addons_adapter_draft", {"addon": ADAPTER_ID, "limit": 2, "offset": 1})
        adapters_require(page.get("controls") == draft["controls"][1:3] and page.get("total") == draft["total"]
                         and page.get("truncated") is True, "draft paging differs")
        self.refused("addons_adapter_draft", {"addon": "no_such_addon"}, "not_found", "with an unknown add-on")
        self.refused("addons_adapter_draft", {"addon": ADAPTER_ID, "limit": 0}, "bad_argument", "with a zero limit")
        adapters_require(protocol_snapshot(self.workspace) == before, "draft changed the workspace")

    def method_route(self) -> None:
        dock = lambda path, cls: {"root": ADAPTER_DOCK, "path": path, "class": cls}  # noqa: E731
        result = self.record("stamp_note", {
            "description": "Stamp a note into the project.", "binding": ADAPTER_ID + "_stamp_note",
            "inputs": {"note": {"type": "string"}}, "arg_kinds": {"note": "plain"}, "method_args": {"note": "@arg:note"},
            "steps": [{"action": "set", "target": dock("NoteInput", "LineEdit"), "value": "@arg:note"},
                      {"action": "press", "target": dock("StampButton", "Button")}],
            "samples": [{"name": "first", "args": {"note": "first"}}, {"name": "second", "args": {"note": "second note"}}]})
        adapters_require(result.get("route") == "method" and result.get("equivalent") is True, "stamp_note did not route to the method")
        comparisons = result.get("comparisons")
        adapters_require(isinstance(comparisons, list) and [c.get("sample") for c in comparisons] == ["first", "second"]
                         and all(c.get("equivalent") is True and c.get("differences") == [] for c in comparisons),
                         "stamp_note sample comparisons differ")
        adapters_require(result.get("requires") == [] and result.get("annotations", {}).get("readOnlyHint") is False,
                         "stamp_note derived capabilities differ")
        samples = result.get("samples")
        adapters_require(isinstance(samples, list) and [s.get("sample") for s in samples] == ["first", "second"]
                         and all(s.get("ok") is True and s.get("dialogs_seen") == [] for s in samples), "stamp_note sample reports differ")
        self.refused("addons_adapter_save", {"addon": ADAPTER_ID, "staging": "bogus"}, "bad_argument", "with a malformed staging id")
        self.refused("addons_adapter_save", {"addon": ADAPTER_ID, "staging": "stg-0123456789abcdef"}, "not_found", "with an unknown staging id")
        self.refused("addons_adapter_save", {"addon": "no_such_addon", "staging": self.staging["stamp_note"]}, "not_found", "with an unknown add-on")
        adapters_require(not self.exists("rah/adapters/%s/adapter.cfg" % ADAPTER_ID), "a refused save wrote an adapter")
        saved = self.save("stamp_note", "method")
        adapters_require(saved.get("tool") == ADAPTER_ID + "_stamp_note", "stamp_note save names another tool")
        adapters_require(self.exists("rah/adapters/%s/.gdignore" % ADAPTER_ID) and self.text("rah/adapters/%s/.gdignore" % ADAPTER_ID) == "",
                         "adapter folder is not hidden from the project")
        config = self.text("rah/adapters/%s/adapter.cfg" % ADAPTER_ID)
        for line in ("api=1", 'id="adapter_fixture"', 'plugin_version="1.0"', "[op.stamp_note]", 'route="method"',
                     'binding="adapter_fixture_stamp_note"'):
            adapters_require(re.search(r"(?m)^" + re.escape(line) + r"$", config) is not None, "adapter.cfg lacks " + line)
        for sample, note in (("first", "first"), ("second", "second note")):
            recording = self.recorded("stamp_note", sample)
            adapters_require(recording.get("args") == {"note": note} and recording.get("addon") == ADAPTER_ID, "recording %s args differ" % sample)
            adapters_require(recording.get("method", {}).get("arguments") == {"note": note}, "recording %s lost the method arguments" % sample)
            log = recording.get("outcome", {}).get("log", {})
            adapters_require(log.get("errors") == [] and log.get("warnings") == [], "recording %s captured replay log noise" % sample)
        self.refused("addons_adapter_save", {"addon": ADAPTER_ID, "staging": self.staging["stamp_note"]}, "exists", "of a saved staging id")
        # Enabling again reports the adapter's background jobs: none, because nothing changed.
        self.call("addons_disable", {"addons": [ADAPTER_ID]}, changed=True)
        again = self.call("addons_enable", {"addons": [ADAPTER_ID]}, changed=True)
        adapters_require(again.get("adapter_jobs") == [], "re-enabling a verified adapter started jobs")
        group = self.group()
        adapters_require(group.get("adapters", {}).get("source") == "project", "adapter source differs")
        adapters_require(self.rows() == {"stamp_note": {"op": "stamp_note", "source": "project", "route": "method", "state": "verified",
                                                         "tool": ADAPTER_ID + "_stamp_note"}}, "stamp_note adapter row differs")
        adapters_require(ADAPTER_ID + "_stamp_note" in group.get("generated", []), "the method route lost its generated tool")
        adapters_require(self.meta(ADAPTER_ID + "_stamp_note") == {"addon": ADAPTER_ID, "op": "stamp_note", "route": "method", "state": "verified"},
                         "stamp_note tool lacks the verified adapter metadata")
        called = self.call(ADAPTER_ID + "_stamp_note", {"note": "gate-note"})
        adapters_require(called.get("value") is True and self.exists("stamped.txt"), "stamp_note call did not stamp")
        adapters_require(self.text("stamped.txt") == "v1:gate-note", "stamp_note call bytes differ")
        adapters_require(called.get("transaction", {}).get("changed") == ["res://stamped.txt"], "stamp_note call transaction differs")
        # Verification replays the add-on on the workspace as it is, so the outputs of earlier calls are taken back first.
        self.revert(called, "stamp_note", "stamped.txt")

    def button_route(self) -> None:
        dock = lambda path, cls: {"root": ADAPTER_DOCK, "path": path, "class": cls}  # noqa: E731
        # The scene the operation edits is saved by the editor once, so every later byte comparison (an undo that restores the
        # scene, a replay of the recording) starts from the editor's own format and not from the hand-written fixture file.
        self.call("scene_open", {"path": ADAPTER_SCENE})
        self.call("scene_save", {"path": ADAPTER_SCENE})
        result = self.record("rename_status", {
            "description": "Rename the status label of the open scene.", "binding": ADAPTER_ID + "_rename_status",
            "inputs": {"title": {"type": "string"}}, "arg_kinds": {"title": "plain"}, "method_args": {"title": "@arg:title"},
            "editor_state": {"scenes": [ADAPTER_SCENE], "current": ADAPTER_SCENE},
            "dialogs": [{"class": "ConfirmationDialog", "title": "Confirm Rename", "owner": "addon", "button": "ok"}],
            "steps": [{"action": "set", "target": dock("NoteInput", "LineEdit"), "value": "@arg:title"},
                      {"action": "press", "target": dock("RenameButton", "Button")}],
            "samples": [{"name": "retitle", "args": {"title": "recorded"}}]})
        adapters_require(result.get("route") == "button" and result.get("equivalent") is False, "rename_status did not route to the button")
        comparisons = result.get("comparisons")
        adapters_require(isinstance(comparisons, list) and len(comparisons) == 1 and comparisons[0].get("equivalent") is False
                         and comparisons[0].get("sample") == "retitle", "rename_status comparison differs")
        differences = comparisons[0].get("differences", [])
        adapters_require([d.get("kind") for d in differences] == ["editor_history"]
                         and ADAPTER_UNDO_ACTION in json.dumps(differences[0].get("expected"))
                         and ADAPTER_UNDO_ACTION not in json.dumps(differences[0].get("actual")),
                         "rename_status undo difference differs")
        adapters_require(result.get("annotations", {}).get("readOnlyHint") is False, "rename_status readOnlyHint differs")
        sample = result.get("samples", [{}])[0]
        dialogs = sample.get("dialogs_seen")
        adapters_require(sample.get("ok") is True and isinstance(dialogs, list) and len(dialogs) == 1
                         and dialogs[0].get("class") == "ConfirmationDialog" and dialogs[0].get("title") == "Confirm Rename"
                         and dialogs[0].get("handler") == 0, "rename_status dialog report differs")
        adapters_require(sample.get("undo_check") == "restores", "rename_status undo check differs")
        self.save("rename_status", "button")
        outcome = self.recorded("rename_status", "retitle").get("outcome", {})
        adapters_require("save_failures" not in outcome, "recording retitle reports scene save failures")
        adapters_require(outcome.get("history", {}).get(ADAPTER_SCENE, {}).get("added") == [ADAPTER_UNDO_ACTION],
                         "recording retitle lost the undo step")
        self.verified("the rename_status save", {"stamp_note", "rename_status"})
        group = self.group()
        name = ADAPTER_ID + "_rename_status"
        adapters_require(name in group.get("tools", []) and name not in group.get("generated", []), "the button route did not replace the generated tool")
        adapters_require(ADAPTER_ID + "_stamp_note" in group.get("generated", []), "the method route lost its generated tool after the button save")
        descriptor = self.tool(name)
        schema = descriptor.get("inputSchema", {})
        adapters_require(set(schema.get("properties", {})) == {"title", "save"} and schema.get("required") == ["title"]
                         and schema.get("additionalProperties") is False, "rename_status schema differs")
        adapters_require("Verified adapter" in descriptor.get("description", "") and descriptor.get("annotations", {}).get("readOnlyHint") is False,
                         "rename_status descriptor is not the adapter's")
        adapters_require(self.meta(name) == {"addon": ADAPTER_ID, "op": "rename_status", "route": "button", "state": "verified"},
                         "rename_status tool lacks the verified adapter metadata")
        # A scene with unsaved changes is never opened over by a button route.
        self.call("node_set_property", {"scene": ADAPTER_SCENE, "node": "StatusLabel", "property": "text", "value": "dirty", "save": False})
        details = self.refused(name, {"title": "blocked"}, "conflict", "with unsaved scene changes")
        adapters_require(details.get("reason") == "unsaved_scene" and details.get("scene") == ADAPTER_SCENE, "unsaved scene refusal differs")
        self.call("editor_undo", {"scene": ADAPTER_SCENE})
        adapters_require(self.call("editor_history", {"scene": ADAPTER_SCENE}).get("position") == -1, "undoing the unsaved edit left it in the history")
        called = self.call(name, {"title": "from-button"})
        added = called.get("history", {}).get(ADAPTER_SCENE, {}).get("added")
        adapters_require(added == [ADAPTER_UNDO_ACTION], "rename_status call history differs")
        adapters_require(len(called.get("dialogs", [])) == 1 and called["dialogs"][0].get("handler") == 0, "rename_status call dialog differs")
        adapters_require(called.get("ui_restored") is True, "rename_status call left the editor UI changed")
        label = self.call("node_get_property", {"scene": ADAPTER_SCENE, "node": "StatusLabel", "property": "text"})
        adapters_require(label.get("value") == "from-button", "rename_status call did not rename the label")
        history = self.call("editor_history", {"scene": ADAPTER_SCENE})
        adapters_require(history.get("actions", [])[-1:] == [ADAPTER_UNDO_ACTION], "rename_status call did not add the add-on's undo step")
        adapters_require(history.get("global", {}).get("actions") == [], "rename_status call touched the global history")
        adapters_require('text = "from-button"' in self.text("main.tscn"), "rename_status call did not save the scene")
        self.call("editor_undo", {"scene": ADAPTER_SCENE})
        label = self.call("node_get_property", {"scene": ADAPTER_SCENE, "node": "StatusLabel", "property": "text"})
        adapters_require(label.get("value") == "initial", "editor_undo did not restore the label")

    def pure_buttons(self) -> None:
        dock = lambda path, cls: {"root": ADAPTER_DOCK, "path": path, "class": cls}  # noqa: E731
        marker = self.record("emit_marker", {
            "description": "Write the marker file.", "steps": [{"action": "press", "target": dock("WriteOnlyViaButton", "Button")}],
            "samples": [{"name": "plain"}]})
        adapters_require(marker.get("route") == "button" and marker.get("comparisons") == [] and marker.get("requires") == [],
                         "emit_marker recording differs")
        self.save("emit_marker", "button")
        self.verified("the emit_marker save", {"stamp_note", "rename_status", "emit_marker"})
        ping = self.record("tool_menu_ping", {
            "description": "Run the tool menu item.",
            "steps": [{"action": "menu", "target": {"root": ADAPTER_MENU, "path": "Adapter Fixture Ping", "class": "PopupMenu"}}],
            "samples": [{"name": "plain"}]})
        adapters_require(ping.get("route") == "button" and ping.get("comparisons") == [] and ping.get("requires") == [],
                         "tool_menu_ping recording differs")
        self.save("tool_menu_ping", "button")
        rows = self.verified("the tool_menu_ping save", {"stamp_note", "rename_status", "emit_marker", "tool_menu_ping"})
        for op in ("rename_status", "emit_marker", "tool_menu_ping"):
            adapters_require(rows[op].get("route") == "button" and rows[op].get("tool") == ADAPTER_ID + "_" + op
                             and rows[op].get("source") == "project", "adapter row of %s differs" % op)
        called = self.call(ADAPTER_ID + "_emit_marker")
        adapters_require(called.get("changed") == ["res://marker.txt"] and self.exists("marker.txt")
                         and self.text("marker.txt") == "marker-v1", "emit_marker call output differs")
        self.revert(called, "emit_marker", "marker.txt")
        called = self.call(ADAPTER_ID + "_tool_menu_ping")
        adapters_require(called.get("changed") == ["res://menu_ping.txt"] and self.exists("menu_ping.txt")
                         and self.text("menu_ping.txt") == "ping-v1", "tool_menu_ping call output differs")
        self.revert(called, "tool_menu_ping", "menu_ping.txt")

    def side_effects(self) -> None:
        dock = lambda path, cls: {"root": ADAPTER_DOCK, "path": path, "class": cls}  # noqa: E731
        info = self.call("host_info", info=True)
        result = self.record("write_external", {
            "description": "Write a file into the user data and start a child process.", "declared_read_only": True,
            "steps": [{"action": "press", "target": dock("ExternalButton", "Button")}], "samples": [{"name": "plain"}]})
        requires = result.get("requires")
        adapters_require(isinstance(requires, list) and "external_side_effects" in requires, "write_external did not measure its user-data write")
        adapters_require("external_process" in requires, "write_external did not measure its child process")
        adapters_require(result.get("annotations", {}).get("readOnlyHint") is False, "write_external kept its declared read-only hint")
        adapters_require(result.get("route") == "button", "write_external did not route to the button")
        user = info.get("paths", {}).get("user_data")
        adapters_require(isinstance(user, str) and bool(user), "host_info lacks the user data path")
        adapters_require(not Path(user).is_dir() or not any(Path(user).rglob("adapter_fixture_side.txt")),
                         "the replay wrote the add-on's user data in this editor")

    def unknown_dialog(self) -> None:
        dock = lambda path, cls: {"root": ADAPTER_DOCK, "path": path, "class": cls}  # noqa: E731
        before = protocol_snapshot(self.workspace)
        rows = self.rows()
        _status, result = self.job("addons_adapter_record", {
            "addon": ADAPTER_ID, "op": "trigger_surprise", "description": "Open the dialog nothing answers.",
            "steps": [{"action": "press", "target": dock("UnknownDialogButton", "Button")}],
            "samples": [{"name": "plain"}]}, state="failed")
        adapters_require(result.get("isError") is True and protocol_error_code(result) == "record_failed",
                         "unknown dialog recording was not refused (%s)" % adapters_code(result))
        details = protocol_error_details(result)
        samples = details.get("samples")
        adapters_require(isinstance(samples, list) and len(samples) == 1 and samples[0].get("ok") is False
                         and samples[0].get("error", {}).get("details", {}).get("code") == "unknown_dialog",
                         "unknown dialog was not reported as unknown_dialog")
        text = json.dumps(result)
        adapters_require("AcceptDialog" in text and "Unexpected Prompt" in text, "unknown dialog report does not name the dialog")
        adapters_require(not adapters_has_path(result), "unknown dialog report leaks a local path")
        adapters_require(protocol_snapshot(self.workspace) == before, "unknown dialog left the project changed")
        adapters_require(self.rows() == rows, "unknown dialog changed the adapter rows")

    def drift(self) -> None:
        for name, old, new in ADAPTER_V2:
            path = self.workspace / "addons" / ADAPTER_ID / name
            source = path.read_text(encoding="utf-8")
            adapters_require(source.count(old) == 1, "the fixture add-on lacks its version 1 text: " + old.split(" ")[-1][:20])
            path.write_text(source.replace(old, new), encoding="utf-8", newline="")
        # A timer or the next call can see the change. Verification runs in the background.
        time.sleep(1.5)
        pending = self.rows()
        for op in ("stamp_note", "emit_marker"):
            # The background verification may already have ended: a disabled op is pending or a mismatch, never callable.
            adapters_require(pending[op].get("state") in ADAPTER_PENDING + ("mismatch",), "op %s stayed callable after the version bump (%s)" % (op, str(pending[op].get("state"))[:16]))
        for name, args in ((ADAPTER_ID + "_stamp_note", {"note": "after the bump"}), (ADAPTER_ID + "_emit_marker", {})):
            # The verification job can finish between two requests: either refusal is right, with the details of its own state.
            code, details = self.refusal(name, args, ("adapter_unverified", "adapter_mismatch"), "after the version bump")
            if code == "adapter_unverified":
                adapters_require(details.get("state") in ADAPTER_PENDING and details.get("recommendation") == "addons_adapter_verify",
                                 "bump refusal of %s differs" % name)
            else:
                adapters_require(details.get("state") == "mismatch" and details.get("recommendation") == "addons_adapter_record"
                                 and details.get("diff", {}).get("differences"), "adapter_mismatch refusal of %s lacks its diff" % name)
        adapters_require(not self.exists("stamped.txt") and not self.exists("marker.txt"), "a call ran against the new version before verification")
        rows = self.settle("the version bump")
        adapters_require(set(rows) == {"stamp_note", "rename_status", "emit_marker", "tool_menu_ping"}, "adapter ops after the version bump differ")
        for op, route in (("stamp_note", "method"), ("emit_marker", "button")):
            row = rows[op]
            adapters_require(row.get("state") == "mismatch" and row.get("route") == route, "op %s did not report a mismatch (%s)" % (op, str(row.get("state"))[:16]))
            diff = row.get("diff", {})
            files = [d for d in diff.get("differences", []) if d.get("kind") == "files"]
            path = "res://stamped.txt" if op == "stamp_note" else "res://marker.txt"
            adapters_require(diff.get("reason") in ("button", "method") and any(d.get("path") == path for d in files),
                             "op %s mismatch lacks its structured diff" % op)
        for op in ("rename_status", "tool_menu_ping"):
            adapters_require(rows[op].get("state") == "verified" and "diff" not in rows[op], "unchanged op %s did not verify again" % op)
        for name, args in ((ADAPTER_ID + "_stamp_note", {"note": "after the bump"}), (ADAPTER_ID + "_emit_marker", {})):
            details = self.refused(name, args, "adapter_mismatch", "after the settled version bump")
            adapters_require(details.get("state") == "mismatch" and details.get("recommendation") == "addons_adapter_record"
                             and details.get("diff", {}).get("differences"), "adapter_mismatch refusal of %s lacks its diff" % name)
        adapters_require(not self.exists("stamped.txt") and not self.exists("marker.txt"), "a disabled tool changed the project")
        # The unchanged operations stay usable, and the explicit verification reports the mismatch with its diff.
        self.call(ADAPTER_ID + "_tool_menu_ping")
        adapters_require(self.text("menu_ping.txt") == "ping-v1", "an unchanged operation changed after the version bump")
        report = self.done("addons_adapter_verify", {"addon": ADAPTER_ID, "op": "stamp_note"})
        ops = report.get("ops")
        adapters_require(isinstance(ops, list) and len(ops) == 1 and ops[0].get("op") == "stamp_note" and ops[0].get("state") == "mismatch"
                         and ops[0].get("diff", {}).get("differences"), "explicit verification of stamp_note differs")
        for args, what in (({"addon": ADAPTER_ID, "op": "no_such_op"}, "an unknown op"), ({"addon": "no_such_addon"}, "an unknown add-on")):
            # A long-running tool answers with its job; the refusal is the job's failure.
            try:
                _status, result = self.job("addons_adapter_verify", args, state="failed")
            except AdapterFailure as error:
                raise AdapterFailure("verification of %s: %s" % (what, error)) from None
            adapters_require(result.get("isError") is True and protocol_error_code(result) == "not_found",
                             "verification of %s did not fail as not_found (%s)" % (what, adapters_code(result) if result.get("isError") is True else "success"))
            adapters_require(not adapters_has_path(result), "verification of %s leaks a local path" % what)

    def hygiene(self) -> None:
        root = self.workspace / "rah" / "adapters" / ADAPTER_ID
        found = {path.relative_to(root).as_posix() for path in root.rglob("*") if path.is_file()}
        adapters_require(found == ADAPTER_FILES, "saved adapter files differ")
        for relative in sorted(found):
            text = (root / relative).read_bytes().decode("utf-8", "replace")
            adapters_require(not adapters_has_path(text), "adapter file %s carries a local path" % relative)

    def shutdown(self, replays: int) -> None:
        code, logged = self.h.finish(replays)
        adapters_require(code == 0, "launcher shutdown failed")
        adapters_require(not logged, "; ".join(logged))


def adapters_scenario(harness: AdapterHarness) -> None:
    run = AdapterRun(harness)
    run.surface()
    run.draft()
    run.method_route()
    run.button_route()
    run.pure_buttons()
    run.side_effects()
    run.unknown_dialog()
    run.drift()
    run.hygiene()
    run.shutdown(ADAPTER_REPLAYS)


def frozen_api_1(harness: AdapterHarness) -> None:
    """Start with files from the original writer and no cached verification state."""
    run = AdapterRun(harness)
    run.call("scene_open", {"path": ADAPTER_SCENE})
    run.call("scene_save", {"path": ADAPTER_SCENE})
    relative = Path("rah") / "adapters" / ADAPTER_ID
    before = protocol_snapshot(harness.project / relative)
    saved = harness.workspace / relative
    adapters_require(protocol_snapshot(saved) == before, "startup changed the frozen API 1 files")
    initial = run.rows()
    adapters_require(set(initial) == {"stamp_note", "rename_status"} and
                     all(row.get("state") == "unverified" for row in initial.values()),
                     "expected two unverified API 1 operations at startup")
    enabled = run.call("addons_enable", {"addons": [ADAPTER_ID]}, changed=True)
    adapters_require(enabled.get("adapter_jobs"), "frozen API 1 recordings did not start verification")
    rows = run.verified("loading API 1 recordings", {"stamp_note", "rename_status"})
    for op, route in (("stamp_note", "method"), ("rename_status", "button")):
        name = ADAPTER_ID + "_" + op
        adapters_require(rows[op]["route"] == route and run.meta(name).get("route") == route,
                         "frozen API 1 route changed for " + op)
    called = run.call(ADAPTER_ID + "_stamp_note", {"note": "legacy"})
    adapters_require(called.get("value") is True and run.text("stamped.txt") == "v1:legacy", "API 1 method output changed")
    run.revert(called, "stamp_note", "stamped.txt")
    renamed = run.call(ADAPTER_ID + "_rename_status", {"title": "legacy"})
    adapters_require(renamed.get("history", {}).get(ADAPTER_SCENE, {}).get("added") == [ADAPTER_UNDO_ACTION],
                     "API 1 button undo history changed")
    label = run.call("node_get_property", {"scene": ADAPTER_SCENE, "node": "StatusLabel", "property": "text"})
    adapters_require(label.get("value") == "legacy", "API 1 button output changed")
    run.shutdown(ADAPTER_API_1_REPLAYS)
    adapters_require(protocol_snapshot(saved) == before, "verification rewrote the frozen API 1 files")


def adapters_noisy(output: str) -> bool:
    clean = re.sub(r"\x1b\[[0-9;:]*m", "", output)
    return bool(re.search(r"\b(ERROR|WARNING|SCRIPT ERROR|SHADER ERROR)\b|Leaked instance|ObjectDB instances leaked|\[rah\] error:", clean))


def adapters_replay_diagnostics(data_root: Path, replays: int | tuple[int, ...] | None) -> list[str]:
    """Every replay editor the launcher recorded kept its own log, numbered from 1 in start order, and each one is quiet.
    A tuple gives the expected replay count per launcher in a shared session."""
    launchers = list(data_root.rglob("launcher.log"))
    if len(launchers) != 1:
        return ["expected one launcher log, found %d" % len(launchers)]
    found = []
    launcher = launchers[0].read_text(encoding="utf-8", errors="replace")
    parts = [launcher]
    if isinstance(replays, tuple):
        launches = len(replays)
        # Each launcher starts generation 1. Job IDs are local to the process, while log numbers continue.
        before, *parts = re.split(r"(?m)^[\d:]{8} rah \S+ session started$", launcher)
        sandboxes = [re.findall(r"(?m)^[\d:]{8} sandbox generation (\d+) started \((.*)\)$", part) for part in parts]
        if before.strip() or sandboxes != [[("1", "sandbox-%d.log" % number)] for number in range(1, launches + 1)]:
            found.append("expected %d launcher processes with one sandbox start each" % launches)
        elif tuple(len(ADAPTER_REPLAY_START.findall(part)) for part in parts) != replays:
            found.append("replay counts differ by launcher")
    elif re.findall(r"(?m)^[\d:]{8} sandbox generation (.*) started \((.*)\)$", launcher) != [("1", "sandbox-1.log")]:
        found.append("expected one sandbox start")
    if any(re.findall(r"(?m)^[\d:]{8} the sandbox exited on shutdown (.*)$", part) != ["(exit code 0)"] for part in parts):
        found.append("sandbox did not shut down cleanly")
    starts = [name for _, name in ADAPTER_REPLAY_START.findall(launcher)]
    # Each operation in these fixtures uses reset isolation and has one editor per request.
    if any(re.findall(r"(?m)^[\d:]{8} replay (\d+) ended: (.*)$", part)
           != [(job, "done (exit code 0)") for job, _ in ADAPTER_REPLAY_START.findall(part)] for part in parts):
        found.append("replay requests did not all finish cleanly in launch order")
    if isinstance(replays, int):
        expected = [replays]
        # Each of the two intermediate versions during drift() can trigger another
        # verification of all four operations. Every extra editor still needs a clean log.
        if replays == ADAPTER_REPLAYS:
            expected.extend(replays + 4 * i for i in range(1, len(ADAPTER_V2)))
        if len(starts) not in expected:
            found.append("launcher recorded %d replay editor starts, expected %s" % (len(starts), " or ".join(map(str, expected))))
    if starts != ["replay-%d.log" % number for number in range(1, len(starts) + 1)]:
        found.append("replay editor starts do not name replay-1.log onwards in order")
    logs = sorted(data_root.rglob("replay-*.log"))
    if set(logs) != {launchers[0].parent / name for name in starts}:
        found.append("replay editor logs differ from the starts the launcher recorded")
    for path in logs:
        output = path.read_text(encoding="utf-8", errors="replace")
        label = path.name if path.name in starts else "unexpected replay log"
        if not output.strip():
            found.append(label + " is empty")
        elif adapters_noisy(output):
            found.append(label + " has errors or warnings")
    return found


def adapters_diagnostics(data_root: Path, stderr: list[str], replays: int | None) -> list[str]:
    """The whole logs of the sandbox editor and of its replay editors, startup to shutdown, and the launcher's stderr."""
    found = []
    logs = list(data_root.rglob("sandbox-*.log"))
    if not logs:
        found.append("sandbox log missing")
    elif len(logs) != 1 or logs[0].name != "sandbox-1.log":
        found.append("expected only sandbox-1.log")
    elif not logs[0].read_bytes().strip():
        found.append("sandbox log is empty")
    for output in [path.read_text(encoding="utf-8", errors="replace") for path in logs] + ["\n".join(stderr)]:
        if adapters_noisy(output):
            found.append("sandbox session has errors or warnings")
    return found + adapters_replay_diagnostics(data_root, replays)


def adapters_case(cfg: rah_build.Config, tmp: Path, scenario=adapters_scenario, *, saved_adapter: Path | None = None) -> list[str]:
    problems: list[str] = []
    client = project = initial = None
    closed = False
    phase = "setup"
    data_root = tmp / "adapters-data"
    try:
        project = fresh_fixture(tmp, "adapters-project", "adapters")
        if saved_adapter:
            saved = project / "rah" / "adapters" / ADAPTER_ID
            shutil.copytree(saved_adapter, saved)
            (saved / ".gdignore").touch()
        initial = protocol_snapshot(project)
        client = start_client(cfg, project, data_root, "gate-adapters")
        init = initialize(client)
        adapters_require("error" not in init and "result" in init, "initialization failed")
        phase = "sandbox"
        reply = addons_request(client, "tools/call", {"name": "host_info", "arguments": {}})
        info = reply.get("result", {}).get("structuredContent", {})
        adapters_require(info.get("ready") is True, "sandbox not ready")
        workspace = Path(info["project"]["path"])
        adapters_require(workspace.is_dir() and canonical(workspace) != canonical(project), "workspace unavailable")

        def request(name, arguments, changed=False):
            answer = addons_request(client, "tools/call", {"name": name, "arguments": arguments}, changed=changed)
            adapters_require("error" not in answer and isinstance(answer.get("result"), dict), "protocol error answered " + name)
            return answer["result"]

        def finish(replays):
            nonlocal closed
            closed = True
            code = client.close()
            return code, adapters_diagnostics(data_root, client.stderr, replays)

        phase = "adapters scenario"
        scenario(AdapterHarness(project, workspace, request, lambda: addons_listing(client), finish))
    except (AdapterFailure, AddonsFailure) as error:
        problems.append(str(error))
    except Exception as error:  # noqa: BLE001
        frame = traceback.extract_tb(error.__traceback__)[-1]
        problems.append(phase + " operation failed: " + type(error).__name__ + " at " + Path(frame.filename).name + ":" + str(frame.lineno))
    finally:
        if client is not None and not closed:
            try:
                if client.close() != 0:
                    problems.append("launcher shutdown failed")
                if phase == "adapters scenario":
                    problems.extend(adapters_diagnostics(data_root, client.stderr, None))
            except Exception:  # noqa: BLE001
                problems.append("launcher cleanup failed")
        if project is not None and initial is not None:
            try:
                if protocol_snapshot(project) != initial:
                    problems.append("source fixture copy changed")
            except Exception:  # noqa: BLE001
                problems.append("source snapshot failed")
    return problems


def gate_adapters(cfg: rah_build.Config, tmp: Path) -> None:
    if not all((cfg.work / "rah" / name).is_file() for name in (EDITOR_EXE, "rah.exe")):
        record("adapters", False, "required adapter binary missing")
        return
    problems = adapters_case(cfg, tmp)
    if not problems:
        problems = adapters_case(cfg, tmp / "api-1", frozen_api_1, saved_adapter=REPO / "tests/fixtures/api_1" / ADAPTER_ID)
    record("adapters", not problems, "; ".join(dict.fromkeys(problems)) if problems else
           "frozen API 1 replay, draft, method route with equivalent bytes, button route with its dialog and undo step, pure button and tool menu "
           "operations, measured side effects, unknown dialog refusal, version-bump drift disabled before use, path-clean "
           "adapter files, a quiet editor shutdown and a quiet log of every replay editor passed")
