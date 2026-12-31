"""Live gate fault injection without requiring editor binaries.

`LiveFake` is a small stateful model of the person's editor (nodes, one scene undo history, a saved
version, an outcome ring) behind both the bridge and the sandbox's `live_call`. Every fault flips one
rule of live mode; the scenario must fail on each, and pass on none of them.
"""
import copy
import hashlib
import json
import os
import re
import shutil
import socket
import sys
import tempfile
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_gates as gates
from gates import live as live_gate

REPO = Path(__file__).resolve().parents[2]
SCENE = "res://main.tscn"
OTHER = "res://player/player.tscn"
TOOL = "res://tool_main.tscn"
TILES = "res://tiles.tscn"
KEYS = "res://keys.tscn"
SPRITES = "res://animated_unit.tscn"
VERSION = {"major": 26, "minor": 3, "patch": 0, "status": "stable", "hash": "fixture"}
RAH_VERSION, PATCH_SERIES, INSTANCE = "0.1.0-dev", "series", "fake-instance"
INITIAL = {".": {"type": "Node2D"}, "Label": {"type": "Label", "text": "RAH fixture"}, "Pickup": {"type": "Area2D"},
           "Pickup/Sprite": {"type": "Sprite2D"}, "Player": {"type": "CharacterBody2D"}}
EXTRA_INITIAL = {
    TOOL: {**INITIAL, "Checker": {"type": "Node", "script": "tool_warning.gd"}},
    TILES: {".": {"type": "Node2D"}, "Empty": {"type": "TileMapLayer"}, "Ground": {"type": "TileMapLayer"}, "Built": {"type": "TileMapLayer"},
            "~cells": {"Empty": [], "Ground": [[0, 0], [3, 0], [5, 5]]}},
    KEYS: {".": {"type": "Node2D"}, "Sprite": {"type": "Sprite2D"}, "Player": {"type": "AnimationPlayer"}},
    SPRITES: {".": {"type": "AnimatedSprite2D"}},
}
TOOL_SCRIPT_SCENES = {TOOL}


class Dropped(Exception):
    """The bridge ran a call and its answer never arrived."""


def serialize(nodes):
    return ("[fake scene]\n" + json.dumps(nodes, sort_keys=True)).encode()


# M6D-D15: the four verified-adapter tools, with the fault that lets each one through (the sandbox and the editor both, or the editor alone).
ADAPTER_FAULT_TOOLS = {"adapter_save_allowed": "addons_adapter_save", "adapter_draft_allowed": "addons_adapter_draft",
                       "adapter_record_allowed": "addons_adapter_record", "adapter_verify_allowed": "addons_adapter_verify"}
ADAPTER_SANDBOX_FAULTS = {"adapter_save_allowed", "adapter_draft_allowed"}


def reason_for(tool):
    if tool.startswith("file_") or tool in ("node_save_branch", "resource_create", "import_set_options", "settings_set",
                                           "project_export", "addons_manifest_save", "addons_manifest_pin", "addons_adapter_save"):
        return "files"
    if tool in gates.LIVE_PROJECT_CODE or tool in ("addons_adapter_draft", "addons_adapter_record", "addons_adapter_verify"):
        return "project_code"
    return "save" if tool == "scene_save" else "not_live"


class SceneState:
    def __init__(self, nodes):
        self.nodes = copy.deepcopy(nodes)
        self.disk_nodes = copy.deepcopy(nodes)
        self.history, self.pos = [], -1
        self.version = self.saved_version = 1

    @property
    def unsaved(self):
        return self.version != self.saved_version

    def reload(self, nodes):
        self.nodes = self.disk_nodes = copy.deepcopy(nodes)
        self.history, self.pos, self.version, self.saved_version = [], -1, 1, 1


FILES = {SCENE: "main.tscn", OTHER: "player/player.tscn"}
EXTRA_FILES = {TOOL: "tool_main.tscn", TILES: "tiles.tscn", KEYS: "keys.tscn", SPRITES: "animated_unit.tscn"}
PROJECT_FILES = {**FILES, **EXTRA_FILES}
OTHER_INITIAL = {".": {"type": "CharacterBody2D"}, "Shape": {"type": "CollisionShape2D"}}


class LiveFake:
    def __init__(self, root: Path, rah: bool = True, fault: str | None = None):
        self.project, self.workspace = root / "project", root / "workspace"
        self.rah, self.fault = rah, fault
        self.scenes = {SCENE: SceneState(INITIAL), OTHER: SceneState(OTHER_INITIAL),
                       **{path: SceneState(nodes) for path, nodes in EXTRA_INITIAL.items()}}
        self.workspace_nodes = {SCENE: copy.deepcopy(INITIAL), OTHER: copy.deepcopy(OTHER_INITIAL)}
        self.origins = {}
        for base in (self.project, self.workspace):
            (base / "player").mkdir(parents=True)
            (base / "project.godot").write_bytes(b"settings")
            for path, name in FILES.items():
                (base / name).write_bytes(serialize(self.scenes[path].nodes))
        for path, name in EXTRA_FILES.items():
            (self.project / name).write_bytes(serialize(self.scenes[path].nodes))
        for path, name in FILES.items():
            self.origins[path] = (self.workspace / name).read_bytes()
        self.open, self.current = [SCENE], SCENE
        self.global_actions = []
        self.ring, self.order, self.evicted, self.seq = {}, [], {}, 0
        self.panel = None  # (scene, player, animation) the person's Animation panel shows, or None.
        # The real user-data root of the person's editor: nothing may be written under it.
        self.real = root / "real-appdata" / "Redot"
        (self.real / "rah").mkdir(parents=True)
        self.started = time.time_ns() - 10 ** 9
        self.busy_hook = self.finishing = self.stopped = False
        self.native_kind = None
        self.override = None
        self.drop_next = False
        self.fake_kind = None
        self.restores = []
        self.calls, self.raw_seen, self.fake_seen = [], [], []

    # -- editor model -----------------------------------------------------------------------------

    @property
    def s(self):
        return self.scenes[self.current]

    @property
    def unsaved(self):
        return self.s.unsaved

    def commit(self, name, new_nodes, live=True):
        s = self.s
        del s.history[s.pos + 1:]
        s.history.append({"name": name, "before": copy.deepcopy(s.nodes), "after": new_nodes, "live": live})
        if self.fault == "multi_action" and live:
            s.history.append({"name": name + " again", "before": copy.deepcopy(new_nodes), "after": new_nodes, "live": True})
            s.version += 1
        s.pos = len(s.history) - 1
        s.nodes = new_nodes
        s.version += 1
        if self.fault == "not_unsaved" and live:
            s.saved_version = s.version
        if self.fault == "global_history" and live:
            self.global_actions.append(name)
        if self.fault == "disk_write" and live:
            (self.project / PROJECT_FILES[self.current]).write_bytes(serialize(s.nodes))
        if self.fault == "workspace_touched" and live:
            (self.workspace / FILES[self.current]).write_bytes(serialize(s.nodes))
        if self.fault == "cache_write" and live:
            (self.project / ".godot").mkdir(exist_ok=True)
            (self.project / ".godot" / "editor_layout.cfg").write_text(str(s.version), encoding="utf-8")

    def save(self):
        s = self.s
        # The fault: a scene with undo history saves differently from the same scene without it.
        (self.project / PROJECT_FILES[self.current]).write_bytes(
            serialize(s.nodes) + (b"x" if self.fault == "save_mismatch" and s.history else b"")
            + (b"y" if self.fault == "erase_unsettled" and self.current in getattr(self, "reopened", set()) and "~cells" in s.nodes else b""))
        s.disk_nodes = copy.deepcopy(s.nodes)
        s.saved_version = s.version

    def info(self, entry=None, before=None, changed=True):
        s = self.s
        return {"scene": self.current, "changed": changed, "history": "scene" if changed else "none", "history_id": 1,
                "action": entry["name"] if entry else "", "version_before": before, "version_after": s.version,
                "unsaved": s.unsaved}

    # -- the bridge -------------------------------------------------------------------------------

    def hello(self):
        data = {"version_info": self.override or VERSION, "redot_version": "26.3", "bridge_version": "0.4.0",
                "project_id": "fixture", "instance_id": INSTANCE, "rah_build": self.rah, "ready": True, "busy": False}
        if self.rah or self.fault == "stock_live_field":
            data["live"] = {"api": 1, "rah_version": RAH_VERSION, "patch_series": PATCH_SERIES, "bridge_instance_id": INSTANCE}
        return data

    def bridge(self, endpoint, body=None, **kw):
        body = body or {}
        if kw.get("token") == "invalid":
            return (200 if self.fault == "auth_missing" else 401), {}
        if kw.get("origin"):
            return 403, {}
        if endpoint == "hello":
            return 200, self.hello()
        if endpoint.startswith("test/"):
            return 200, self.test_hook(endpoint[5:], body)
        if endpoint.startswith("live/"):
            if self.stopped and self.fault != "after_quit_ok":
                raise gates.HandoffFailure("bridge request failed")
            if not self.rah:
                return (200 if self.fault == "stock_404" else 404), ({"ok": True} if self.fault == "stock_404" else {})
            self.raw_seen.append(endpoint)
            if endpoint == "live/status":
                problem = None if self.fault == "status_version_ignored" else self.version_problem(body)
                return 200, problem or {"ok": True, "result": self.status_result(body.get("call_id"))}
            return 200, self.bridge_call(body)
        return 200, {}

    def raw(self, endpoint, body=None, token=None, origin=False):
        if origin:
            return (200 if self.fault == "origin_allowed" else 403), {}
        if token is None:
            return 401, {}
        return self.bridge(endpoint, body)

    def person_changed(self):
        """Any history change outside a live call is the person's: every action in every history is theirs now."""
        for state in self.scenes.values():
            for entry in state.history:
                entry["live"] = False

    def contract(self):
        return {"live_api": 1, "rah_version": RAH_VERSION, "patch_series": PATCH_SERIES}

    def test_hook(self, name, body):
        path = body.get("path")
        if name == "open_scene":
            if path not in self.open:
                self.open.append(path)
            self.current = path
            return {"open": True, "path": path, "properties": copy.deepcopy(self.scenes[path].nodes)}
        if name == "open_animation":
            self.panel = (body["scene"], body["player"], body["animation"])
            if "pin" in body:
                self.pinned = bool(body["pin"])
            return {"scene": body["scene"], "player": body["player"], "animation": body["animation"],
                    "assigned": body["animation"], "pinned": bool(getattr(self, "pinned", False))}
        if name == "close_scene":
            if self.panel and self.panel[0] == path:
                self.panel = None
            self.reopened = getattr(self, "reopened", set()) | {path}
            if path in self.open:
                self.open.remove(path)
            # The scene comes back from disk with a fresh history.
            self.scenes[path].reload(self.scenes[path].disk_nodes)
            return {"closed": True}
        if name == "mark_unsaved":
            self.current = path
            self.commit("RAH bridge test edit", {**copy.deepcopy(self.s.nodes), ".": {"type": "Node2D", "editor_description": str(len(self.s.history))}}, live=False)
            return {"path": path, "unsaved": self.unsaved}
        if name == "save_scene":
            self.current = path
            self.save()
            return {"path": path, "saved": True, "sha256": "x", "unsaved": self.unsaved}
        if name == "live_busy":
            self.busy_hook = bool(body["enabled"]) and self.fault != "busy_ignored"
            return {"enabled": self.busy_hook}
        if name == "live_native_busy":
            kind = body["kind"]
            self.native_kind = None if kind == "clear" else kind
            return {"kind": kind, "visible": kind != "clear"}
        if name == "inspect_node":
            return {"scene": body["scene"], "node": body["node"]}
        if name == "inspector_merge":
            self.current = body["scene"]
            live = self.bridge_call({"call_id": "hook-merge-%d" % len(self.calls), "tool": "node_set_property", "version_info": VERSION,
                                     **self.contract(), "arguments": {"scene": body["scene"], "node": body["node"], "property": body["property"],
                                                                     "value": body["live_value"]}})
            # The person's Inspector edit of the same property merges into the live action: one action, the person's now.
            entry = self.s.history[self.s.pos]
            self.s.nodes[body["node"]][body["property"]] = body["person_value"]
            entry["after"] = copy.deepcopy(self.s.nodes)
            if self.fault != "merge_stays_live":
                self.person_changed()
            return {"live": {"ok": live["ok"]}, "inspector_edited": True, "value": body["person_value"]}
        if name in ("person_undo", "person_redo"):
            s = self.s
            redo = name == "person_redo"
            index = s.pos + 1 if redo else s.pos
            if (redo and index >= len(s.history)) or (not redo and index < 0):
                return {"error": "nothing to " + name[7:]}
            entry = s.history[index]
            s.nodes = copy.deepcopy(entry["after"] if redo else entry["before"])
            s.pos += 1 if redo else -1
            s.version += 1 if redo else -1
            if self.fault != "ownership_kept":
                self.person_changed()
            return {"pressed": "Redo" if redo else "Undo"}
        if name == "version_override":
            self.override = None if self.fault == "version_ignored" else body.get("version_info")
            if self.override == VERSION:
                self.override = None
            return {"version_info": self.override or VERSION}
        if name == "drop_response":
            self.drop_next = self.fault != "lost_ignored"
            return {"armed": True}
        return {}

    def version_problem(self, body):
        """The editor's whole-contract check, before a replay is looked up or anything runs."""
        info = body.get("version_info")
        local = self.override or VERSION
        ok = isinstance(info, dict)
        reason = "redot_version"
        if ok:
            for key in ("major", "minor", "patch"):
                value = info.get(key)
                whole = isinstance(value, (int, float)) and (float(value).is_integer() or self.fault == "fractional_accepted")
                ok = ok and whole and int(value) == local[key]
            ok = ok and info.get("status") == local["status"]
        if ok and (body.get("live_api") != 1 or isinstance(body.get("live_api"), bool)):
            ok, reason = False, "live_api"
        if ok and (body.get("rah_version") != RAH_VERSION or body.get("patch_series") != PATCH_SERIES):
            ok, reason = False, "rah_version"
        if ok or self.fault == "version_ignored":
            return None
        return {"ok": False, "error": "version", "details": {"code": "version_mismatch", "reason": reason}}

    def outcome_for(self, call_id):
        if call_id in self.ring:
            fingerprint, reply, seq = self.ring[call_id]
            details = reply.get("details", {}) if isinstance(reply.get("details"), dict) else {}
            if self.fault == "found_plain":
                return {"found": True, "reply": reply}
            return {"found": True, "bridge_instance_id": INSTANCE, "seq": seq, "fingerprint": fingerprint, "ok": reply["ok"], "error": reply.get("error"),
                    "code": details.get("code"), "reason": details.get("reason"), "rolled_back": details.get("rolled_back"), "reply": reply}
        if self.fault == "found_plain":
            return {"found": False}
        return {"found": False, "ambiguous": self.fault != "not_ambiguous", "status": "unknown", "evicted": call_id in self.evicted}

    def ring_state(self):
        seqs = [self.ring[call_id][2] for call_id in self.order]
        return {"capacity": 64 if self.fault != "ring_capacity" else 8, "count": len(self.order), "oldest_seq": seqs[0] if seqs else 0, "latest_seq": self.seq}

    def status_result(self, call_id, body=None):
        s = self.s
        outcome = self.outcome_for(call_id) if call_id is not None else None
        return {"current_scene": self.current, "open_scenes": [{"path": p, "current": p == self.current, "unsaved": self.scenes[p].unsaved} for p in self.open],
                "scene_history": {"actions": [e["name"] for e in s.history], "position": s.pos, "unsaved": s.unsaved},
                "tools": sorted(gates.LIVE_TOOLS), "outcome": outcome, "bridge_instance_id": INSTANCE, "ring": self.ring_state()}

    def remember(self, call_id, fingerprint, envelope):
        if self.fault == "ring_forgets" or (self.fault == "failure_not_recorded" and not envelope["ok"]):
            return
        self.seq += 1
        self.ring[call_id] = (fingerprint, {k: v for k, v in envelope.items() if k != "replayed"}, self.seq)
        self.order.append(call_id)
        while len(self.order) > (64 if self.fault != "ring_capacity" else 8):
            gone = self.order.pop(0)
            self.ring.pop(gone, None)
            self.evicted[gone] = True
            # The fault: an old bridge forgot the ids it evicted first once 4,096 had been evicted.
            while self.fault == "evicted_capped" and len(self.evicted) > 4096:
                self.evicted.pop(next(iter(self.evicted)))

    def bridge_call(self, body):
        call_id, tool, arguments = body["call_id"], body["tool"], body["arguments"]
        fingerprint = json.dumps([tool, arguments], sort_keys=True)
        if self.fault == "fingerprint_rounded":
            # The fault: numbers are compared at 14 digits, as the default JSON text of an older bridge did.
            fingerprint = json.dumps(json.loads(fingerprint, parse_float=lambda text: float("%.14g" % float(text))), sort_keys=True)
        if self.fault != "contract_after_replay":
            problem = self.version_problem(body)
            if problem:
                return problem
        if call_id in self.ring and self.fault != "idempotent_broken":
            if self.ring[call_id][0] != fingerprint:
                return {"ok": False, "error": "reused", "details": {"code": "conflict", "reason": "call_id_reused", "call_id": call_id}}
            return {**self.ring[call_id][1], "replayed": True}
        if self.fault == "contract_after_replay":
            problem = self.version_problem(body)
            if problem:
                return problem
        if call_id in self.evicted and self.fault != "evicted_reruns":
            return {"ok": False, "error": "evicted", "details": {"code": "conflict", "reason": "call_id_evicted", "call_id": call_id}}
        if self.finishing and self.fault != "finishing_not_busy":
            return {"ok": False, "error": "busy", "details": {"code": "busy", "reason": "handoff_finishing"}}
        if self.busy_hook:
            return {"ok": False, "error": "busy", "details": {"code": "busy", "reason": "test", "call_id": call_id}}
        if tool == "host_info":
            return {"ok": False, "error": "no", "details": {"code": "unsupported", "reason": "not_live"}}
        envelope = self.native(tool, arguments)
        if not envelope["ok"]:
            envelope.setdefault("details", {})["call_id"] = call_id
        self.remember(call_id, fingerprint, envelope)
        if self.fault == "log_leak":
            envelope["log"] = ["private"]
        if self.drop_next and tool not in ("editor_history",):
            self.drop_next = False
            raise Dropped()
        return envelope

    def refusal(self, code, reason, **extra):
        return {"ok": False, "error": reason, "details": {"code": code, "reason": reason, **extra}}

    def native(self, tool, arguments):
        if tool not in gates.LIVE_TOOLS:
            if tool == "file_move" and self.fault == "file_move_allowed":
                return {"ok": True, "result": {}, "live": self.info()}
            if tool == "scene_save" and self.fault == "scene_save_allowed":
                return {"ok": True, "result": {}, "live": self.info()}
            if tool == "node_attach_script" and self.fault == "attach_script_allowed":
                return {"ok": True, "result": {}, "live": self.info()}
            if tool == "script_validate" and self.fault == "script_validate_allowed":
                return {"ok": True, "result": {"scripts": []}, "live": self.info(changed=False)}
            if ADAPTER_FAULT_TOOLS.get(self.fault) == tool:
                return {"ok": True, "result": {}, "live": self.info(changed=False)}
            return self.refusal("unsupported", reason_for(tool))
        writes = gates.LIVE_WRITES
        # The editor's own idle check: a dialog or a focused text field holds every write back (a read is not held).
        if tool in writes and self.native_kind and self.fault != "native_ignored":
            return self.refusal("busy", "dialog" if self.native_kind == "dialog" else "text_focus")
        named = arguments.get("scene", arguments.get("path"))
        scanned = named if named in self.scenes else self.current
        if tool in ("node_get_property", "property_list", "tileset_info") or tool in writes:
            if scanned in TOOL_SCRIPT_SCENES and self.fault != "tool_script_allowed":
                return self.refusal("unsupported", "project_code")
        if tool == "scene_read":
            if arguments.get("path") == "res://never_loaded.tscn" and self.fault != "uncached_read":
                return self.refusal("unsupported", "not_cached")
            return {"ok": True, "result": {"path": arguments.get("path"), "nodes": [{"path": "."}],
                                           "dependencies": ["res://player/player.tscn"]}, "live": self.info(changed=False)}
        if tool == "tileset_info" and str(arguments.get("path", "")).endswith(".tres") and self.fault != "tres_read":
            return self.refusal("unsupported", "external_resource")
        if tool in ("node_add", "node_change_type") and arguments.get("type") == "RAHFixtureHero" and self.fault != "script_class_allowed":
            return self.refusal("unsupported", "project_code")
        if tool == "node_set_property" and isinstance(arguments.get("value"), dict) and self.fault != "object_value_allowed":
            value = arguments["value"]
            if "resource" in value or "new" in value or "Object" in str(value.get("text", "")):
                return self.refusal("unsupported", "object_value")
        if tool == "class_docs":
            # Built-in classes only: a project's script class would load its script.
            if arguments.get("class") == "FixtureStats" and self.fault != "script_docs_allowed":
                return self.refusal("unsupported", "project_code")
            if "search" in arguments:
                return {"ok": True, "result": {"classes": ["FixtureStats"] if self.fault == "script_docs_listed" else []}, "live": self.info(changed=False)}
            return {"ok": True, "result": {"class": arguments.get("class")}, "live": self.info(changed=False)}
        if tool == "node_duplicate" and arguments.get("scene") == live_gate.SCENE and "Player" in arguments.get("nodes", []) and self.fault != "instance_duplicated":
            return self.refusal("unsupported", "project_code")
        if tool == "tilemap_cells":
            cells = self.scenes[arguments["scene"]].nodes.get("~cells", {}).get(arguments["node"], [])
            return {"ok": True, "result": {"cells": [{"cell": cell, "source": 0, "atlas_coords": [0, 0], "alternative": 0} for cell in sorted(cells)],
                                           "total": len(cells)}, "live": self.info(changed=False)}
        if tool in gates.LIVE_READS and tool not in ("node_get_property", "editor_history", "scene_list_open", "property_list"):
            return {"ok": True, "result": {}, "live": self.info(changed=False)}
        required = {"node_add": ("scene", "type"), "node_set_property": ("scene", "node", "property", "value")}
        if any(key not in arguments for key in required.get(tool, ())):
            return {"ok": False, "protocol_error": True, "error": tool + ": missing required argument"} \
                if self.fault != "schema_failed" else {"ok": False, "error": "x", "details": {"code": "failed"}}
        if tool == "node_set_property" and arguments.get("property") == "no_such_property":
            return self.refusal("bad_argument", "property")
        if tool in writes and arguments.get("save") is True and self.fault != "save_true":
            return self.refusal("unsupported", "save")
        if tool == "resource_set_property" and arguments["path"].endswith(".tres") and self.fault != "external_resource":
            return self.refusal("unsupported", "external_resource")
        if tool == "editor_undo" and "resource" in arguments:
            return self.refusal("unsupported", "resource_history")
        if tool in writes:
            scene = arguments.get("scene", arguments.get("path"))
            if scene != self.current:
                if scene in self.open:
                    if self.fault != "non_current":
                        return self.refusal("not_open", "not_current", current=self.current)
                elif self.fault == "closed_scene":
                    self.open.append(scene)
                else:
                    return self.refusal("not_open", "not_open", current=self.current)
        scene = arguments.get("scene", self.current)
        s = self.scenes.get(scene, self.s) if scene in self.scenes and self.fault in ("non_current", "closed_scene") and tool in writes else self.s
        # A person's undone edit (a redo step that is not a live action) is never erased by a live write.
        if tool in writes and tool not in ("editor_undo", "editor_redo") and self.fault != "redo_erased":
            if any(not entry["live"] for entry in s.history[s.pos + 1:]):
                return self.refusal("conflict", "redo_stack_present", history="scene")
        before = s.version
        nodes = copy.deepcopy(s.nodes)
        if tool in ("animation_key_insert", "animation_key_move", "animation_key_delete") \
                and self.panel != (arguments["scene"], arguments["player"], arguments["animation"]):
            if self.fault != "untargeted_allowed":
                return self.refusal("not_ready", "animation_panel_untargeted")
            # The fault: the editor takes the player itself, and the animation's pose lands on the nodes outside any undo step.
            s.nodes = nodes = {**nodes, "Sprite": {**nodes.get("Sprite", {}), "position": "posed"}}
        if tool == "editor_history":
            return {"ok": True, "result": {"actions": [e["name"] for e in s.history], "position": s.pos, "unsaved": s.unsaved,
                                           "global": {"actions": list(self.global_actions), "position": len(self.global_actions) - 1, "unsaved": False},
                                           "selection": [], "scene": self.current}, "live": self.info(changed=False)}
        if tool == "scene_list_open":
            return {"ok": True, "result": {"scenes": []}, "live": self.info(changed=False)}
        if tool == "node_get_property":
            return {"ok": True, "result": {"value": s.nodes.get(arguments["node"], {}).get(arguments["property"])}, "live": self.info(changed=False)}
        if tool in ("editor_undo", "editor_redo"):
            redo = tool == "editor_redo"
            index = s.pos + 1 if redo else s.pos
            if (redo and index >= len(s.history)) or (not redo and index < 0):
                if self.fault == "no_history_missing" and not redo:
                    return {"ok": True, "result": {}, "live": self.info(changed=False)}
                return self.refusal("no_history", "no_history")
            entry = s.history[index]
            if not entry["live"] and self.fault != "person_undone":
                return self.refusal("conflict", "person_action", action=entry["name"])
            s.nodes = copy.deepcopy(entry["after"] if redo else entry["before"])
            if self.fault == "undo_inexact" and not redo and "Label" in s.nodes:
                s.nodes["Label"] = {**s.nodes["Label"], "text": "residue"}
            s.pos += 1 if redo else -1
            s.version += 1 if redo else -1
            return {"ok": True, "result": {"scene": self.current}, "live": self.info(entry, before)}
        result = {}
        if tool == "node_add":
            parent = arguments.get("parent", ".")
            path = arguments.get("name", "Node")
            nodes[path if parent == "." else parent + "/" + path] = {"type": arguments["type"]}
        elif tool == "node_set_property":
            nodes[arguments["node"]] = {**nodes[arguments["node"]], arguments["property"]: json.dumps(arguments["value"])
                                       if isinstance(arguments["value"], dict) else arguments["value"]}
        elif tool == "node_rename":
            for key in list(nodes):
                if key == arguments["node"] or key.startswith(arguments["node"] + "/"):
                    nodes[arguments["name"] + key[len(arguments["node"]):]] = nodes.pop(key)
        elif tool == "node_reparent":
            for source in arguments["nodes"]:
                for key in list(nodes):
                    if key == source or key.startswith(source + "/"):
                        nodes[arguments["new_parent"] + "/" + key] = nodes.pop(key)
            result = {"nodes": [arguments["new_parent"] + "/" + n for n in arguments["nodes"]]}
        elif tool == "node_duplicate":
            copies = []
            for source in arguments["nodes"]:
                copies.append(source + "2")
                for key in list(nodes):
                    if key == source or key.startswith(source + "/"):
                        nodes[source + "2" + key[len(source):]] = copy.deepcopy(nodes[key])
            result = {"duplicates": copies}
        elif tool == "sprite_art_create_sibling":
            nodes["Pickup/CollisionPolygon2D"] = {"type": "CollisionPolygon2D"}
        elif tool == "node_delete":
            for target in arguments["nodes"]:
                for key in list(nodes):
                    if key == target or key.startswith(target + "/"):
                        nodes.pop(key)
        elif tool == "animation_key_insert":
            if self.fault != "edit_not_landing":
                nodes["~keys"] = {"times": sorted(nodes.get("~keys", {}).get("times", []) + [arguments["time"]])}
            else:
                nodes["~elsewhere"] = {"edited": True}
        elif tool == "animation_key_move":
            times = list(nodes["~keys"]["times"])
            times.remove(arguments["keys"][0]["time"])
            nodes["~keys"] = {"times": sorted(times + [arguments["keys"][0]["time"] + arguments["offset"]])}
        elif tool == "animation_key_delete":
            times = list(nodes["~keys"]["times"])
            times.remove(arguments["keys"][0]["time"])
            nodes["~keys"] = {"times": times}
            if not times:
                nodes.pop("~keys")
        elif tool == "tilemap_paint":
            cells = [list(cell) for cell in nodes.get("~cells", {}).get(arguments["node"], [])]
            points = [list(point) for point in arguments["points"]]
            cells = [cell for cell in cells if cell not in points] if arguments.get("erase") else cells + [p for p in points if p not in cells]
            if self.fault == "erase_ignored" and arguments.get("erase"):
                cells = [list(cell) for cell in nodes.get("~cells", {}).get(arguments["node"], [])]
            nodes["~cells"] = {**nodes.get("~cells", {}), arguments["node"]: cells}
        elif tool in ("resource_set_property", "tileset_atlas_set_property", "sprite_frames_animation_add", "sprite_frames_add_from_sheet", "tileset_atlas_add"):
            nodes["~" + tool] = {"arguments": json.dumps(arguments, sort_keys=True)}
        self.commit(tool, nodes)
        return {"ok": True, "result": result, "live": self.info(self.s.history[self.s.pos], before)}

    # -- the sandbox ------------------------------------------------------------------------------

    def call(self, name, args=None, expected_error=None):
        args = args or {}
        self.calls.append(name)
        error = None
        data = {}
        if name == "host_info":
            data = {"live_api": 1, "rah_version": "0.1.0-dev", "patch_series": "series", "ready": True, "paths": {}}
        elif name == "live_status":
            error, data = self.sandbox_status(args)
        elif name == "live_call":
            error, data = self.sandbox_live(args)
        elif name == "node_set_property":
            nodes = self.workspace_nodes[args["scene"]]
            nodes[args["node"]] = {**nodes[args["node"]], args["property"]: args["value"]}
            (self.workspace / FILES[args["scene"]]).write_bytes(serialize(nodes))
        elif name == "handoff_prepare":
            data = {"changes": [{"path": path} for path, file in FILES.items() if (self.workspace / file).read_bytes() != self.origins[path]]}
        elif name == "handoff_apply":
            data = self.apply()
        elif name == "handoff_revert":
            self.revert(args["restore_id"])
        elif name == "handoff_status":
            data = {"handoffs": [{"restore_id": r["id"], "reverted": r["reverted"]} for r in self.restores]}
        if expected_error:
            if error is None or error.get("code") != expected_error:
                raise gates.HandoffFailure("sandbox refusal code differs: " + name)
            return error
        if error is not None:
            raise gates.HandoffFailure("sandbox tool call failed: " + name)
        return data

    def sandbox_support(self):
        if self.stopped and self.fault != "after_quit_ok":
            return {"code": "bridge_unavailable", "reason": "bridge_unavailable"}
        if self.fake_kind == "stock":
            return {"code": "unsupported", "reason": "stock_editor"}
        if self.fake_kind == "old_bridge":
            return {"code": "unsupported", "reason": "bridge_version"}
        if self.fake_kind == "other_build":
            return {"code": "version_mismatch", "reason": "rah_version"}
        if not self.rah and self.fault != "stock_supported":
            return {"code": "unsupported", "reason": "stock_editor"}
        if self.override and self.override != VERSION and self.fault != "version_ignored":
            return {"code": "version_mismatch", "reason": "redot_version"}
        return None

    def sandbox_status(self, args):
        """(error, data) of the sandbox's live_status."""
        problem = self.sandbox_support()
        if problem:
            return None, {"supported": False, "reason": problem["reason"], "bridge": {"found": problem["reason"] != "bridge_unavailable", "live": False}}
        if self.fake_kind == "mismatch":
            # The bridge passes the sandbox's checks and refuses on its own; its reason is the answer.
            self.fake_seen.extend(["/v1/live/status"])
            return ({"code": "bridge_unavailable", "reason": "bridge_unavailable"} if self.fault == "status_error_lost" else
                    {"code": "version_mismatch", "reason": "redot_version"}), {}
        data = self.status_result(args.get("call_id"))
        return None, {"supported": True, "bridge": {"found": True, "live": True}, **data}

    def sandbox_live(self, args):
        tool, arguments = args["tool"], args.get("arguments", {})
        if tool not in gates.LIVE_TOOLS:
            if not (tool == "file_move" and self.fault == "file_move_allowed") and not (tool == "node_attach_script" and self.fault == "attach_script_allowed") \
                    and not (tool == "script_validate" and self.fault == "script_validate_allowed") \
                    and not (self.fault in ADAPTER_SANDBOX_FAULTS and ADAPTER_FAULT_TOOLS[self.fault] == tool):
                return {"code": "unsupported", "reason": reason_for(tool), "tool": tool}, {}
        if tool == "host_info":
            return {"code": "unsupported", "reason": "not_live"}, {}
        problem = self.sandbox_support()
        if problem:
            return {"code": problem["code"], "reason": problem["reason"]}, {}
        if self.fake_kind == "mismatch":
            self.fake_seen.extend(["/v1/live/call"])
            return {"code": "version_mismatch", "reason": "redot_version"}, {}
        call_id = args.get("call_id") or "live-%d" % len(self.calls)
        body = {"call_id": call_id, "tool": tool, "arguments": arguments, "version_info": VERSION, **self.contract()}
        try:
            envelope = self.bridge_call(body)
        except Dropped:
            return {"code": "unknown_outcome", "call_id": call_id, "reconcile": "live_status"}, {}
        if not envelope["ok"]:
            details = dict(envelope.get("details", {}))
            if envelope.get("protocol_error"):
                details.update(code="bad_argument", reason="schema")
            details.setdefault("code", "failed")
            return details, {}
        reply = {"call_id": call_id, "tool": tool, "result": envelope["result"], "live": envelope["live"]}
        for key in ("replayed", "log"):
            if key in envelope:
                reply[key] = envelope[key]
        return None, reply

    def apply(self):
        changed = [path for path, file in FILES.items() if (self.workspace / file).read_bytes() != self.origins[path]]
        for path in changed:
            scene = self.scenes[path]
            if path in self.open and self.rah and scene.unsaved and self.fault != "handoff_not_blocked":
                return {"status": "refused", "refused": [{"reason": "unsaved"}]}
            if path in self.open and not self.rah:
                return {"status": "refused", "refused": [{"reason": "open_scene"}]}
        restore = {"id": "restore-%d" % len(self.restores), "files": {}, "nodes": {}, "reverted": False}
        for path in changed:
            file = self.project / FILES[path]
            restore["files"][path] = file.read_bytes()
            restore["nodes"][path] = copy.deepcopy(self.scenes[path].disk_nodes)
            file.write_bytes((self.workspace / FILES[path]).read_bytes())
            self.origins[path] = file.read_bytes()
            if self.rah:
                self.scenes[path].reload(self.workspace_nodes[path])
        self.restores.append(restore)
        return {"status": "applied", "restore_id": restore["id"], "refused": []}

    def revert(self, restore_id):
        for restore in self.restores:
            if restore["id"] == restore_id:
                for path, data in restore["files"].items():
                    (self.project / FILES[path]).write_bytes(data)
                    self.origins[path] = data
                    if self.rah:
                        self.scenes[path].reload(restore["nodes"][path])
                restore["reverted"] = True

    # -- harness ----------------------------------------------------------------------------------

    def harness(self):
        def header_auth(endpoint):
            self.header_checked = endpoint
            if self.fault == "no_header_auth":
                raise gates.HandoffFailure("header authentication did not refuse")

        def oversized(endpoint):
            self.oversized_checked = endpoint
            if self.fault == "no_limit":
                raise gates.HandoffFailure("the live body limit did not refuse before reading")

        def fake_bridge(kind, action):
            self.fake_kind = kind
            try:
                action()
            finally:
                self.fake_kind = None
            seen = ["/v1/hello"] + (["/v1/live/call"] if self.fault == "fake_bridge_request" else [])
            if kind == "mismatch":
                seen += self.fake_seen
            self.fake_seen = []
            return seen

        def during_apply(probe):
            self.finishing = True
            try:
                probed = probe()
            finally:
                self.finishing = False
            return self.call("handoff_apply")["status"], probed

        def stop_person():
            self.stopped = True
            # The faults: an editor that writes to the real user data only while it shuts down.
            if self.fault == "shutdown_leak":
                (self.real / "editor_settings-4.tres").write_text("written at exit", encoding="utf-8")
            if self.fault == "shutdown_bridge_leak":
                (self.real / "rah" / "bridge-fixture.json").write_text("{}", encoding="utf-8")

        def isolation():
            if self.fault == "isolation_leak":
                raise gates.HandoffFailure("the bridge file leaked to the real user data")

        def after_exit():
            # The gate's own scan of the real user data, over a folder the fake editors may write to.
            leaks = gates.live_shutdown_leaks([self.real], self.started, "bridge-fixture.json")
            gates.handoff_require(not leaks, "; ".join(leaks))

        hooks = gates.HandoffTestHooks(lambda endpoint, body=None: self.bridge(endpoint, body)[1])
        return gates.LiveHarness(self.project, self.workspace, self.call, self.bridge, self.raw, self.hello, hooks, token="token",
                                 header_auth=header_auth, oversized=oversized, fake_bridge=fake_bridge,
                                 during_apply=during_apply, stop_person=stop_person, isolation=isolation, extras=self.rah,
                                 after_exit=after_exit)


# Every injected fault and the message of the one check that must catch it. The patterns are disjoint: a fault's message
# matches its own pattern and no other fault's (checked), so a scenario that failed for the wrong reason fails the test.
RAH_FAULTS = {
    "disk_write": r"a live edit wrote the scene file",
    "multi_action": r"a live edit made more than one undo action",
    "not_unsaved": r"a live edit left the scene looking saved",
    "global_history": r"a live call touched the global history",
    "save_true": r"refusal of node_add \(unsupported save\)",
    "closed_scene": r"refusal of node_add \(not_open not_open\)",
    "non_current": r"refusal of node_add \(not_open not_current\)",
    "file_move_allowed": r"refusal of file_move \(unsupported files\)",
    "scene_save_allowed": r"the editor accepted a refused tool: scene_save",
    "external_resource": r"refusal of resource_set_property \(unsupported external_resource\)",
    "busy_ignored": r"refusal of node_add \(busy test\)",
    "person_undone": r"refusal of editor_undo \(conflict person_action\) with \{\"scene\": \"res://main.tscn\"\}",
    "auth_missing": r"bridge accepted a bad token on live/call",
    "origin_allowed": r"bridge accepted an Origin header on live/call",
    "no_header_auth": r"header authentication did not refuse",
    "no_limit": r"the live body limit did not refuse before reading",
    "version_ignored": r"refusal of node_add \(version_mismatch redot_version\)",
    "idempotent_broken": r"a repeated call_id was not answered from the record",
    "lost_ignored": r"refusal of node_add \(unknown_outcome None\)",
    "ring_forgets": r"live_status lost a recorded call",
    "log_leak": r"live reply leaks the editor log",
    "undo_inexact": r"undoing every live edit did not restore the scene",
    "workspace_touched": r"live edits changed project or workspace files",
    "handoff_not_blocked": r"a handoff did not wait for the person to save the live edit",
    "finishing_not_busy": r"a live call ran while a handoff finished",
    "fake_bridge_request": r"a request reached a bridge that cannot run live calls",
    "no_history_missing": r"refusal of editor_undo \(no_history None\)",
    "save_mismatch": r"the person's save after redo and undo differs from the baseline bytes",
    "isolation_leak": r"^the bridge file leaked to the real user data$",
    "shutdown_leak": r"the editors wrote to the real user data during shutdown: editor_settings-4\.tres",
    "shutdown_bridge_leak": r"the bridge file leaked to the real user data after shutdown",
    "script_validate_allowed": r"refusal of script_validate \(unsupported project_code\)",
    "adapter_save_allowed": r"refusal of addons_adapter_save \(unsupported files\)",
    "adapter_draft_allowed": r"refusal of addons_adapter_draft \(unsupported project_code\)",
    "adapter_record_allowed": r"the editor accepted a refused tool: addons_adapter_record",
    "adapter_verify_allowed": r"the editor accepted a refused tool: addons_adapter_verify",
    "script_docs_allowed": r"refusal of class_docs \(unsupported project_code\) with \{\"class\": \"FixtureStats\"\}",
    "script_docs_listed": r"live class_docs lists a project script class",
    "instance_duplicated": r"refusal of node_duplicate \(unsupported project_code\)",
    "fingerprint_rounded": r"refusal of node_set_property \(conflict call_id_reused\) with .*\"value\": 0\.3\}",
    "evicted_capped": r"an id evicted more than 4,096 calls ago ran again: gate-idem-1",
    "untargeted_allowed": r"refusal of animation_key_insert \(not_ready animation_panel_untargeted\)",
    "erase_ignored": r"the erased cells are still in the live scene",
    "schema_failed": r"refusal of node_add \(bad_argument None\) with \{\}",
    "after_quit_ok": r"a live call to a stopped editor was not refused as bridge_unavailable",
    "attach_script_allowed": r"refusal of node_attach_script \(unsupported project_code\)",
    "tool_script_allowed": r"refusal of node_add \(unsupported project_code\) with \{\"name\": \"NoTool\"",
    "uncached_read": r"refusal of scene_read \(unsupported not_cached\)",
    "tres_read": r"refusal of tileset_info \(unsupported external_resource\)",
    "script_class_allowed": r"refusal of node_add \(unsupported project_code\) with \{\"name\": \"ScriptClass\"",
    "object_value_allowed": r"refusal of node_set_property \(unsupported object_value\)",
    "native_ignored": r"refusal of node_add \(busy dialog\)",
    "redo_erased": r"\{\"name\": \"LiveRefused\", ",
    "ownership_kept": r"\{\"name\": \"LiveRefusedAfterRedo\", ",
    "merge_stays_live": r"refusal of editor_undo \(conflict person_action\) with \{\"save\": false",
    "fractional_accepted": r"the editor accepted a fractional major on live/call",
    "status_version_ignored": r"the editor accepted a fractional major on live/status",
    "contract_after_replay": r"a replay was answered across the contract",
    "found_plain": r"live_status's outcome lacks the recorded answer's fields",
    "not_ambiguous": r"live_status claimed to know a call it never saw",
    "failure_not_recorded": r"live_status did not record a failed call",
    "evicted_reruns": r"a retry of an evicted call id ran again",
    "ring_capacity": r"live_status lacks the outcome ring's retention",
    "cache_write": r"live edits changed the editor's cache folder: editor_layout.cfg",
    "status_error_lost": r"live_status did not pass on the editor's version_mismatch",
    "edit_not_landing": r"the live key did not land in the scene the person saved",
    "erase_unsettled": r"erased cells did not settle cleanly on the person's save",
}
STOCK_FAULTS = {
    "stock_404": r"stock bridge answers live/call",
    "stock_supported": r"stock live_status differs",
    "stock_live_field": r"stock bridge hello differs",
}


class LiveScenarioTests(unittest.TestCase):
    def run_scenario(self, rah=True, fault=None):
        with tempfile.TemporaryDirectory() as folder, patch.object(live_gate.time, "sleep"):
            fake = LiveFake(Path(folder), rah, fault)
            (gates.live_rah_scenario if rah else gates.live_stock_scenario)(fake.harness())
            self.assertTrue(fake.stopped)
            return fake

    def test_rah_and_stock_scenarios_pass(self):
        fake = self.run_scenario(True)
        self.assertEqual(fake.header_checked, "live/call")
        self.assertEqual(fake.oversized_checked, "live/call")
        # The sandbox's live calls reached the bridge; nothing live reached the stock model.
        self.assertIn("live/status", fake.raw_seen)
        stock = self.run_scenario(False)
        self.assertNotIn("live/call", stock.raw_seen)

    def failures(self, rah, faults):
        """The message each fault's scenario run fails with; a fault that does not fail the scenario is a test failure."""
        found = {}
        for fault in faults:
            with self.subTest(fault=fault):
                with self.assertRaises(gates.HandoffFailure) as raised:
                    self.run_scenario(rah, fault)
                found[fault] = str(raised.exception)
        return found

    def assert_isolated(self, expected, found):
        """Every fault fails its own check, and no fault's message is another fault's: nothing is masked by a shared check."""
        self.assertEqual(set(expected), set(found))
        for fault, message in found.items():
            with self.subTest(fault=fault):
                self.assertRegex(message, expected[fault])
                others = [other for other in expected if other != fault and re.search(expected[other], message)]
                self.assertEqual(others, [], "the message of " + fault + " also matches other faults' checks")

    def test_each_rah_fault_fails_its_own_check(self):
        self.assert_isolated(RAH_FAULTS, self.failures(True, RAH_FAULTS))

    def test_each_stock_fault_fails_its_own_check(self):
        self.assert_isolated(STOCK_FAULTS, self.failures(False, STOCK_FAULTS))

    def test_stock_scenario_requires_live_endpoints_absent(self):
        with tempfile.TemporaryDirectory() as folder:
            fake = LiveFake(Path(folder), False)
            with patch.object(fake, "bridge", side_effect=lambda endpoint, body=None, **kw: (200, {"rah_build": False, "bridge_version": "0.4.0"})):
                harness = fake.harness()
                with self.assertRaises(gates.HandoffFailure):
                    gates.live_stock_scenario(harness)


class LiveHelpersTests(unittest.TestCase):
    def test_tool_sets_match_the_native_table(self):
        source = (REPO / "engine/modules/rah/rah_live.cpp").read_text(encoding="utf-8")
        entries = re.findall(r'\{ "([a-z_0-9]+)", RAHLive::(READ|WRITE|HISTORY), "([a-z]*)", (?:true|false) \}', source)
        reads = {n for n, kind, _ in entries if kind == "READ"}
        writes = {n for n, kind, _ in entries if kind in ("WRITE", "HISTORY")}
        self.assertEqual(gates.LIVE_DESCRIPTOR_TOOLS, reads | writes)
        self.assertEqual(gates.LIVE_READS | {"host_info"}, reads)
        self.assertEqual(gates.LIVE_WRITES, writes)
        self.assertEqual(len(entries), 43)
        self.assertEqual(gates.LIVE_TOOLS, gates.LIVE_DESCRIPTOR_TOOLS - {"host_info"})
        # The six tools that open or run project code are not live and are named as such.
        self.assertEqual(set(gates.LIVE_PROJECT_CODE), {"config_warnings", "resource_read", "script_validate", "node_instance", "node_attach_script", "node_detach_script"})
        self.assertFalse(set(gates.LIVE_PROJECT_CODE) & gates.LIVE_DESCRIPTOR_TOOLS)

    def test_adapter_refusals_match_the_native_table(self):
        source = (REPO / "engine/modules/rah/rah_live.cpp").read_text(encoding="utf-8")
        body = source[source.index("String refusal_reason"):source.index("String refusal_message")]
        branches = re.findall(r'if \((.*?)\) \{\s*return "([a-z_]+)";', body, re.S)
        self.assertEqual(set(gates.LIVE_ADAPTER_TOOLS), {"addons_adapter_save", "addons_adapter_draft", "addons_adapter_record", "addons_adapter_verify"})
        for tool, (reason, arguments) in gates.LIVE_ADAPTER_TOOLS.items():
            self.assertEqual([found for condition, found in branches if '"%s"' % tool in condition], [reason], tool)
            self.assertEqual(reason_for(tool), reason)
            self.assertNotIn(tool, gates.LIVE_TOOLS)
            self.assertEqual(arguments["addon"], "adapter_fixture")

    def test_call_args_only_carry_a_call_id_when_given(self):
        self.assertEqual(gates.live_call_args("node_add", {"a": 1}), {"tool": "node_add", "arguments": {"a": 1}})
        self.assertEqual(gates.live_call_args("node_add", {}, "id"), {"tool": "node_add", "arguments": {}, "call_id": "id"})

    def test_oversized_check_requires_413_before_the_body(self):
        peer = Mock()
        peer.__enter__ = Mock(return_value=peer)
        peer.__exit__ = Mock(return_value=False)
        peer.recv.side_effect = [b"HTTP/1.1 413 Content Too Large\r\nContent-Length: 0\r\n\r\n"]
        with patch.object(gates.socket, "create_connection", return_value=peer):
            gates.live_oversized({"port": 1234, "token": "t" * 64}, "live/call")
        sent = peer.sendall.call_args.args[0]
        self.assertTrue(sent.endswith(b"\r\n\r\n"))
        self.assertIn(b"Content-Length: 300000", sent)
        self.assertIn(b"Authorization: Bearer " + b"t" * 64, sent)
        peer.recv.side_effect = [b"HTTP/1.1 200 OK\r\n\r\n"]
        with patch.object(gates.socket, "create_connection", return_value=peer), self.assertRaises(gates.HandoffFailure):
            gates.live_oversized({"port": 1234, "token": "t" * 64}, "live/call")

    def test_header_auth_takes_the_live_endpoint(self):
        peer = Mock()
        peer.__enter__ = Mock(return_value=peer)
        peer.__exit__ = Mock(return_value=False)
        peer.recv.side_effect = [b"HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\n\r\n", b""]
        with patch.object(gates.socket, "create_connection", return_value=peer):
            gates.handoff_header_auth({"port": 1234}, "live/call")
        self.assertIn(b"POST /v1/live/call HTTP/1.1", peer.sendall.call_args.args[0])
        peer.recv.side_effect = [b"HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\n\r\n", b""]
        with patch.object(gates.socket, "create_connection", return_value=peer):
            gates.handoff_header_auth({"port": 1234})
        self.assertIn(b"POST /v1/handoff/apply HTTP/1.1", peer.sendall.call_args.args[0])

    def test_fake_bridge_listener_proves_the_token_and_restores_discovery(self):
        with tempfile.TemporaryDirectory() as folder:
            discovery = Path(folder) / "bridge.json"
            record = {"port": 1, "token": "ab" * 32, "project_id": "fixture", "pid": 1}
            discovery.write_text(json.dumps(record), encoding="utf-8")
            original = discovery.read_bytes()
            hello = {"version_info": VERSION, "redot_version": "26.3"}
            seen_during = []

            def action():
                seen_during.append(json.loads(discovery.read_text(encoding="utf-8"))["port"])
                connection = gates.http.client.HTTPConnection("127.0.0.1", seen_during[0], timeout=5)
                connection.request("POST", "/v1/hello", json.dumps({"nonce": "n" * 64}), {"Content-Type": "application/json"})
                reply = json.loads(connection.getresponse().read())
                connection.close()
                self.assertFalse(reply["rah_build"])
                self.assertNotIn("live", reply)

            with patch.object(live_gate, "handoff_http", return_value=(200, hello)):
                seen = gates.live_fake_bridge(Path(folder), discovery, "stock", action)
            self.assertEqual(seen, ["/v1/hello"])
            self.assertEqual(discovery.read_bytes(), original)
            self.assertNotEqual(seen_during[0], 1)

    def test_module_patching_reaches_the_live_gate(self):
        sentinel = Mock()
        with patch.object(gates, "handoff_http", sentinel), patch.object(gates, "handoff_header_auth", sentinel):
            self.assertIs(live_gate.handoff_http, sentinel)
            self.assertIs(live_gate.handoff_header_auth, sentinel)
        self.assertIsNot(live_gate.handoff_http, sentinel)
        self.assertIn(live_gate, gates._SUBMODULES)

    def test_gate_records_one_result_and_skips_missing_binaries(self):
        with tempfile.TemporaryDirectory() as folder, patch.object(gates, "record") as record:
            gates.gate_live(SimpleNamespace(work=Path(folder)), Path(folder))
        record.assert_called_once_with("live", False, "required live binary missing")
        with tempfile.TemporaryDirectory() as folder, patch.object(gates, "REPO", Path(folder)), patch.object(gates, "record") as record:
            gates.gate_live(SimpleNamespace(work=Path(folder)), Path(folder))
        record.assert_called_once_with("live", False, "bridge add-on missing")

    def test_gate_runs_both_editors_and_reports_every_problem(self):
        with tempfile.TemporaryDirectory() as folder:
            work = Path(folder)
            for flavor, names in (("stock", (gates.CONSOLE_EXE,)), ("rah", (gates.CONSOLE_EXE, gates.EDITOR_EXE, "rah.exe"))):
                (work / flavor).mkdir()
                for name in names:
                    (work / flavor / name).write_bytes(b"")
            with patch.object(live_gate, "live_case", side_effect=[[], ["person editor crashed"]]) as case, \
                    patch.object(gates, "record") as record:
                gates.gate_live(SimpleNamespace(work=work), work)
            self.assertEqual([c.args[2] for c in case.call_args_list], ["rah", "stock"])
            self.assertEqual(record.call_args.args[:2], ("live", False))
            self.assertIn("stock: person editor crashed", record.call_args.args[2])
            with patch.object(live_gate, "live_case", return_value=[]) as case, patch.object(gates, "record") as record:
                gates.gate_live(SimpleNamespace(work=work), work)
            self.assertEqual(record.call_args.args[:2], ("live", True))
            self.assertEqual(case.call_count, 2)

    def test_lock_retry_requires_no_other_problem(self):
        for extra in ([], ["launcher shutdown failed"]):
            problems = ["live files locked", *extra]
            with self.subTest(extra=extra), patch.object(Path, "is_file", return_value=True), \
                    patch.object(gates.time, "sleep"), patch.object(gates, "record") as record, \
                    patch.object(live_gate, "live_case", side_effect=[problems, [], []]) as case:
                gates.gate_live(SimpleNamespace(work=Path("work")), Path("tmp"))
                expected = ["rah", "stock"] if extra else ["rah", "rah", "stock"]
                self.assertEqual([call.args[2] for call in case.call_args_list], expected)
                self.assertEqual(record.call_args.args[:2], ("live", not extra))
                if extra:
                    self.assertIn(extra[0], record.call_args.args[2])

    def test_shutdown_scan_covers_both_user_data_roots(self):
        with tempfile.TemporaryDirectory() as folder:
            roaming, local = Path(folder) / "roaming" / "Redot", Path(folder) / "local" / "Redot"
            for root in (roaming, local):
                (root / "rah").mkdir(parents=True)
            since = time.time_ns() - 10 ** 9
            self.assertEqual(live_gate.live_shutdown_leaks([roaming, local], since, "bridge-x.json"), [])
            # A file that is older than the case is not the editors'.
            old = local / "old.cfg"
            old.write_text("old", encoding="utf-8")
            os.utime(old, ns=(since - 10 ** 9, since - 10 ** 9))
            self.assertEqual(live_gate.live_shutdown_leaks([roaming, local], since, "bridge-x.json"), [])
            # A write under either root while the editors shut down fails with its own diagnostic.
            for root, name in ((roaming, "editor_settings.tres"), (local, "cache.bin")):
                (root / name).write_text("new", encoding="utf-8")
                leaks = live_gate.live_shutdown_leaks([roaming, local], since, "bridge-x.json")
                self.assertEqual(leaks, ["the editors wrote to the real user data during shutdown: " + ", ".join(sorted(
                    n for n in ("editor_settings.tres", "cache.bin") if (roaming / n).exists() or (local / n).exists()))])
            (local / "rah" / "bridge-x.json").write_text("{}", encoding="utf-8")
            leaks = live_gate.live_shutdown_leaks([roaming, local], since, "bridge-x.json")
            self.assertIn("the bridge file leaked to the real user data after shutdown", leaks)

    def test_live_case_scans_both_roots_before_and_after_the_editors_exit(self):
        source = (REPO / "tools/gates/live.py").read_text(encoding="utf-8")
        self.assertIn('os.environ.get("APPDATA"), os.environ.get("LOCALAPPDATA")', source)
        # The scan that runs while the bridge is up, and the one after the person's editor and the sandbox have both exited.
        self.assertIn("live_real_writes(real_roots, started)", source)
        self.assertEqual(source.count("live_shutdown_leaks(real_roots, started, discovery.name)"), 2)
        self.assertIn("harness.after_exit()", source)

    def test_live_gate_names_no_local_path_or_user(self):
        source = (REPO / "tools/gates/live.py").read_text(encoding="utf-8")
        self.assertIsNone(re.search(r"(?<![A-Za-z])[A-Za-z]:[\\/]", source))
        for folder in ("Us" + "ers", "ho" + "me"):
            self.assertNotIn("/" + folder + "/", source)


if __name__ == "__main__":
    unittest.main()
