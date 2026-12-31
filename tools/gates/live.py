"""Live (M6c step 6) gate: edits in a person's own RAH editor, one undo step each, never saved.

One `live` result covers two person editors: the RAH editor (live_status and live_call reach the
bridge's /v1/live/* endpoints) and stock Redot (no endpoints, `unsupported`). The scenarios take a
`LiveHarness`, so tests/tools/test_live_gate.py can drive them with a stateful fake and break one rule
at a time.
"""

from __future__ import annotations

from pathlib import Path
import base64
import hashlib
import hmac
import http.server
import json
import os
import re
import shutil
import socket
import subprocess
import threading
import time
import traceback

import rah_build  # noqa: E402

from .common import CONSOLE_EXE, EDITOR_EXE, ProcessJob, REPO, fresh_fixture, initialize, inside, isolated_env, problem_lines, record, run_bounded, start_client
from .handoff import (
    HandoffFailure,
    HandoffTestHooks,
    handoff_bridge_file,
    handoff_finish_person,
    handoff_header_auth,
    handoff_http,
    handoff_http_raw,
    handoff_request_quit,
    handoff_require,
    handoff_wait_bridge,
    handoff_wait_ready,
    handoff_watchdog,
)
from .protocol import protocol_error_details, protocol_has_path, protocol_snapshot

SCENE = "res://main.tscn"
OTHER_SCENE = "res://player/player.tscn"

# M6C-D39, D43: the core tools whose descriptors declare the `live` context. host_info is the bridge's own question.
# Live mode never runs project code and never loads from disk, so config_warnings, resource_read, script_validate,
# node_instance, node_attach_script and node_detach_script stay in the sandbox (refused as project_code).
LIVE_READS = frozenset({
    "scene_list_open", "editor_history", "node_get_property", "property_list", "animation_keys",
    "sprite_frames_info", "sprite_art_preview", "tileset_info", "tilemap_cells", "project_info", "settings_get",
    "class_docs", "file_list", "scene_read", "guide", "known_issues",
})
LIVE_WRITES = frozenset({
    "node_add", "node_rename", "node_reparent", "node_delete", "node_duplicate", "node_change_type",
    "node_set_property", "resource_set_property",
    "animation_key_insert", "animation_key_delete", "animation_key_move",
    "sprite_art_create_sibling", "sprite_art_convert", "sprite_frames_add_from_sheet", "sprite_frames_animation_add",
    "sprite_frames_animation_set", "tileset_atlas_add", "tileset_atlas_set_property", "tileset_tiles_auto",
    "tileset_tiles_create", "tileset_tiles_remove", "tileset_alternative_create", "tilemap_paint", "tilemap_paint_terrain",
    "editor_undo", "editor_redo",
})
# Tools that open or run project code, or load a file to answer.
LIVE_PROJECT_CODE = {
    "config_warnings": {"path": "res://main.tscn"}, "resource_read": {"path": "res://data/stats.tres"},
    "script_validate": {"path": "res://main.gd"},
    "node_instance": {"scene": "res://main.tscn", "path": "res://player/player.tscn"},
    "node_attach_script": {"scene": "res://main.tscn", "nodes": ["Label"], "script": "res://main.gd"},
    "node_detach_script": {"scene": "res://main.tscn", "nodes": ["Label"]},
}
# M6D-D15: the verified-adapter core tools. Saving writes project files; drafting, recording and verifying run the add-on's
# code in the sandbox and its replay editor. Live mode refuses all four, and the editor refuses them again on its own.
LIVE_ADAPTER_TOOLS = {
    "addons_adapter_save": ("files", {"addon": "adapter_fixture", "staging": "stg-0123456789abcdef"}),
    "addons_adapter_draft": ("project_code", {"addon": "adapter_fixture"}),
    "addons_adapter_record": ("project_code", {"addon": "adapter_fixture", "op": "stamp_note", "steps": [], "samples": []}),
    "addons_adapter_verify": ("project_code", {"addon": "adapter_fixture"}),
}
LIVE_TOOLS = LIVE_READS | LIVE_WRITES  # What live_status lists.
LIVE_DESCRIPTOR_TOOLS = LIVE_TOOLS | {"host_info"}  # Every descriptor that carries the live context.
ENVELOPE_KEYS = {"ok", "result", "error", "details", "protocol_error", "live", "replayed"}
RING = 64  # The bridge keeps this many call outcomes.
FLOOD = 4200  # Calls pushed past the ring: more than the 4,096 evicted ids an earlier bridge remembered.
TOOL_SCENE = "res://tool_main.tscn"  # A copy of the fixture scene that keeps its @tool script.


class LiveHarness:
    """What a scenario needs from the editors; the real harness and the test fake both fill it in."""

    def __init__(self, project: Path, workspace: Path, call, bridge, raw, hello, hooks, *, token=None, header_auth=None,
                 oversized=None, fake_bridge=None, during_apply=None, stop_person=None, isolation=None, extras=False, after_exit=None):
        self.project = project
        self.workspace = workspace
        self.call = call  # call(name, args=None, expected_error=None) -> structuredContent or error details.
        self.bridge = bridge  # bridge(endpoint, body=None, **kw) -> (HTTP status, JSON) with the proof checked.
        self.raw = raw  # raw(endpoint, body, token=None, origin=False) -> (HTTP status, JSON), no proof.
        self.hello = hello  # hello() -> the bridge's /v1/hello answer.
        self.hooks = hooks
        self.token = token  # The bridge token, for requests the proof helpers cannot make (an Origin header).
        self.header_auth = header_auth  # header_auth(endpoint): refused 401 before any body.
        self.oversized = oversized  # oversized(endpoint): authorized but over the body limit -> 413.
        self.fake_bridge = fake_bridge  # fake_bridge(kind, action) -> the paths the fake listener saw.
        self.during_apply = during_apply  # during_apply(probe) -> (apply status, probe result).
        self.stop_person = stop_person
        self.isolation = isolation  # isolation(): raises when a path leaked outside the isolated folders.
        self.extras = extras  # True when the person's project also holds the tile, animation and sprite scenes.
        self.after_exit = after_exit  # after_exit(): both editors have exited; raises when either wrote to the real user data.


def live_cache(project: Path) -> dict:
    """sha256 of every file in the editor's cache folder (.godot), which the project snapshot leaves out."""
    root = project / ".godot"
    result = {}
    for base, _folders, files in os.walk(root):
        for name in files:
            if name.startswith("rah-gate-quit-"):
                continue  # The gate's own shutdown request.
            path = Path(base) / name
            try:
                result[path.relative_to(root).as_posix()] = hashlib.sha256(path.read_bytes()).hexdigest()
            except OSError:
                result[path.relative_to(root).as_posix()] = "unreadable"  # A file the editor is replacing right now.
    return result


def live_cache_changes(before: dict, after: dict) -> list:
    return sorted(name for name in set(before) | set(after) if before.get(name) != after.get(name))


def whole(value) -> bool:
    """A JSON number that is a whole number (the editor's JSON writes 64 as 64.0 on its way through the sandbox)."""
    return isinstance(value, (int, float)) and not isinstance(value, bool) and float(value).is_integer()


def live_sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def live_call_args(tool: str, arguments: dict, call_id: str | None = None) -> dict:
    body = {"tool": tool, "arguments": arguments}
    if call_id is not None:
        body["call_id"] = call_id
    return body


class LiveSession:
    """Helpers around one harness: tool calls, raw envelopes and the invariants every live call keeps."""

    def __init__(self, harness: LiveHarness):
        self.h = harness
        self.main = harness.project / "main.tscn"
        self.ids = 0

    # -- calls ------------------------------------------------------------------------------------

    def live(self, tool: str, arguments: dict, call_id: str | None = None) -> dict:
        try:
            reply = self.h.call("live_call", live_call_args(tool, arguments, call_id))
        except HandoffFailure as error:
            raise HandoffFailure("live call of %s with %s failed: %s" % (tool, json.dumps(arguments, sort_keys=True)[:140], error)) from None
        handoff_require(reply.get("tool") == tool and isinstance(reply.get("call_id"), str) and reply["call_id"]
                        and isinstance(reply.get("live"), dict) and "result" in reply, "live reply shape differs")
        handoff_require(not ({"log", "late_log"} & set(reply)), "live reply leaks the editor log")
        return reply

    def refused(self, tool: str, arguments: dict, code: str, reason: str | None = None, call_id: str | None = None) -> dict:
        try:
            details = self.h.call("live_call", live_call_args(tool, arguments, call_id), expected_error=code)
        except HandoffFailure as error:
            raise HandoffFailure("live refusal of %s (%s %s) with %s differs: %s" % (
                tool, code, reason, json.dumps(arguments, sort_keys=True)[:140], error)) from None
        if reason is not None:
            handoff_require(details.get("reason") == reason, "live refusal reason differs: %s (%s, got %s)" % (tool, reason, details.get("reason")))
        return details

    def read(self, tool: str, arguments: dict | None = None) -> dict:
        reply = self.live(tool, arguments or {})
        handoff_require(reply["live"].get("changed") is False and reply["live"].get("history") == "none",
                        "a live read changed history")
        return reply["result"]

    def history(self) -> dict:
        return self.read("editor_history", {"scene": SCENE})

    def history_of(self, scene: str) -> dict:
        return self.read("editor_history", {"scene": scene})

    def call_status(self) -> dict:
        return self.h.call("live_status")

    def contract(self, **changes) -> dict:
        """The version fields every POST to the bridge states (M6C-D45), with any of them changed."""
        hello = self.h.hello()
        body = {"version_info": dict(hello.get("version_info") or {}), "live_api": 1,
                "rah_version": hello["live"]["rah_version"], "patch_series": hello["live"]["patch_series"]}
        body.update(changes)
        return body

    def envelope(self, tool: str, arguments: dict, call_id: str | None = None):
        """One authenticated raw /v1/live/call, as a sandbox's bridge client would send it."""
        self.ids += 1
        body = {"call_id": call_id or "gate-raw-%d" % self.ids, "tool": tool, "arguments": arguments, **self.contract()}
        return self.h.bridge("live/call", body)

    def check_envelope(self, code: int, data: dict) -> dict:
        handoff_require(code == 200 and isinstance(data, dict) and "ok" in data, "live envelope is not HTTP 200 JSON")
        handoff_require(set(data) <= ENVELOPE_KEYS, "live envelope carries unexpected fields (editor log?)")
        return data

    # -- invariants -------------------------------------------------------------------------------

    def unchanged(self, action, *, history: bool = True):
        """Run a refused or read-only action: no project file, workspace file or history entry may change."""
        project, workspace = protocol_snapshot(self.h.project), protocol_snapshot(self.h.workspace)
        before = self.history() if history else None
        # An action that fails its own expectation is the failure to report; the invariants below are checked only after
        # an action that did what it was asked, so one broken rule never hides behind another's message.
        result = action()
        handoff_require(protocol_snapshot(self.h.project) == project, "a refused live call changed project files")
        handoff_require(protocol_snapshot(self.h.workspace) == workspace, "a refused live call changed the workspace")
        if history:
            after = self.history()
            handoff_require(after["actions"] == before["actions"] and after["position"] == before["position"]
                            and after["unsaved"] == before["unsaved"] and after["global"] == before["global"],
                            "a refused live call changed an undo history")
        return result


def live_tile_bytes(data: bytes) -> bytes:
    """A scene's bytes with each layer's cells in one order. The cells come back in the order the edits made them, which is
    the engine's own and not part of what a tile edit and its undo promise (the cell set is read back separately)."""
    def normal(match):
        raw = base64.b64decode(match.group(2))
        body = raw[2:]
        if len(raw) < 2 or len(body) % 12:
            return match.group(0)
        cells = sorted(body[i:i + 12] for i in range(0, len(body), 12))
        return match.group(1) + base64.b64encode(raw[:2] + b"".join(cells)) + match.group(3)
    return re.sub(rb'(tile_map_data = PackedByteArray\(")([A-Za-z0-9+/=]*)("\))', normal, data)


def live_actions(session: LiveSession, count: int, position: int, unsaved: bool, global_before: dict) -> None:
    history = session.history()
    handoff_require(len(history["actions"]) >= count and history["position"] == position and history["unsaved"] is unsaved,
                    "scene history differs after a live call")
    handoff_require(history["global"] == global_before, "a live call touched the global history")


def live_edit_ops(session: LiveSession) -> list:
    return [
        ("node_add", {"scene": SCENE, "parent": ".", "type": "Node2D", "name": "LiveA"}),
        ("node_set_property", {"scene": SCENE, "node": "LiveA", "property": "position",
                               "value": {"type": "Vector2", "text": "Vector2(12, 34)"}}),
        ("node_set_property", {"scene": SCENE, "node": "Label", "property": "text", "value": "live text"}),
        ("node_rename", {"scene": SCENE, "node": "LiveA", "name": "LiveB"}),
        ("node_add", {"scene": SCENE, "parent": ".", "type": "Node2D", "name": "LiveC"}),
        ("node_reparent", {"scene": SCENE, "nodes": ["LiveC"], "new_parent": "LiveB"}),
        ("node_duplicate", {"scene": SCENE, "nodes": ["LiveB"]}),
        ("sprite_art_create_sibling", {"scene": SCENE, "node": "Pickup/Sprite", "kind": "collision_polygon"}),
    ]


TILES = "res://tiles.tscn"
KEYS = "res://keys.tscn"
SPRITES = "res://animated_unit.tscn"


def live_extra_scenario(harness: LiveHarness, session: LiveSession) -> None:
    """Built-in resources, animation keys, a TileSet and TileMapLayer cells, edited live and saved by the person."""
    hooks, live = harness.hooks, session.live
    project = harness.project

    def person_save(scene: str) -> bytes:
        handoff_require(hooks.save_scene(scene).get("saved") is True, "the person's save failed: " + scene)
        return (project / scene.removeprefix("res://")).read_bytes()

    def settled(scene: str) -> bytes:
        """The person's saves until two in a row agree: the editor adds UIDs to a fixture's files the first time it saves."""
        previous = person_save(scene)
        for _ in range(3):
            time.sleep(1.0)
            current = person_save(scene)
            if current == previous:
                time.sleep(1.0)  # Whatever the editor writes after a save is done before anything is watched.
                return current
            previous = current
        raise HandoffFailure("the person's saves of %s never settled" % scene)

    def same(got: bytes, expected: bytes, message: str) -> None:
        """The saved bytes are the expected bytes; a difference names its first differing line."""
        if got != expected:
            have, want = got.decode("utf-8", "replace").splitlines(), expected.decode("utf-8", "replace").splitlines()
            index = next((i for i, pair in enumerate(zip(have, want)) if pair[0] != pair[1]), min(len(have), len(want)))
            raise HandoffFailure("%s (line %d: %r, expected %r)" % (message, index + 1, have[index][:80] if index < len(have) else None,
                                                                      want[index][:80] if index < len(want) else None))

    def edit(scene: str, tool: str, arguments: dict, count: int) -> dict:
        reply = live(tool, arguments)
        info = reply["live"]
        history = session.history_of(scene)
        handoff_require(info.get("changed") is True and info.get("history") == "scene" and info.get("scene") == scene
                        and info.get("version_after") == info.get("version_before") + 1 and info.get("unsaved") is True,
                        "live edit report differs: " + tool)
        handoff_require(history["position"] == count - 1 and len(history["actions"]) >= count, "scene history differs after " + tool)
        return reply

    # --- A built-in TileSet: a resource property, an atlas source property, then TileMapLayer cells painted and erased.
    handoff_require(hooks.open_scene(TILES).get("open") is True, "the tile scene did not open")
    baseline = settled(TILES)
    quiet = live_cache(project)
    edit(TILES, "resource_set_property", {"path": TILES, "sub_resource": "TileSet_7osof", "property": "resource_name", "value": "live tile set"}, 1)
    edit(TILES, "tileset_atlas_set_property", {"path": TILES, "sub_resource": "TileSet_7osof", "source": 0, "property": "name", "value": "Built tiles"}, 2)
    # An imported image may be loaded to make an atlas source (never a file that could hold a script).
    edit(TILES, "tileset_atlas_add", {"path": TILES, "sub_resource": "TileSet_7osof", "texture": "res://extra.png"}, 3)
    time.sleep(1.5)
    changed = live_cache_changes(quiet, live_cache(project))
    handoff_require(not changed, "live TileSet edits changed the editor's cache folder: " + ", ".join(changed[:5]))
    saved = person_save(TILES)
    handoff_require(b"live tile set" in saved and b"Built tiles" in saved and b"extra.png" in saved,
                    "the live TileSet edits did not land in the scene the person saved")
    for _ in range(3):
        live("editor_undo", {"scene": TILES})
    same(person_save(TILES), baseline, "undoing the TileSet edits did not restore the scene bytes")
    # --- Tile cells: paint one cell, erase two, read both back from the live scene, then undo each step.
    def cells(node: str) -> list:
        """The cells of a layer as the live scene holds them, as sorted [x, y] pairs."""
        data = session.read("tilemap_cells", {"scene": TILES, "node": node})
        handoff_require(isinstance(data.get("cells"), list) and data.get("total") == len(data["cells"]), "tilemap_cells shape differs: " + node)
        return sorted([int(c) for c in item["cell"]] for item in data["cells"])

    empty_before, ground_before = cells("Empty"), cells("Ground")
    handoff_require([2, 2] not in empty_before and [0, 0] in ground_before and [3, 0] in ground_before,
                    "the tile fixture does not hold the cells the gate paints and erases")
    edit(TILES, "tilemap_paint", {"scene": TILES, "node": "Empty", "tool": "paint", "points": [[2, 2]], "tiles": [{"source": 0, "atlas_coords": [0, 0]}]}, 1)
    painted = session.read("tilemap_cells", {"scene": TILES, "node": "Empty"})
    handoff_require(sorted(empty_before + [[2, 2]]) == cells("Empty") and any(
        item["cell"] == [2, 2] and item["source"] == 0 and item["atlas_coords"] == [0, 0] for item in painted["cells"]),
        "the painted cell is not in the live scene")
    edit(TILES, "tilemap_paint", {"scene": TILES, "node": "Ground", "tool": "paint", "points": [[0, 0], [3, 0]], "erase": True}, 2)
    erased = cells("Ground")
    # The pencil joins its points with a line, so the cells between the two may go too; nothing else does, and nothing is added.
    gone = [c for c in ground_before if c not in erased]
    handoff_require([0, 0] not in erased and [3, 0] not in erased and all(c in ground_before for c in erased)
                    and all(c[1] == 0 and 0 <= c[0] <= 3 for c in gone), "the erased cells are still in the live scene")
    handoff_require(cells("Empty") == sorted(empty_before + [[2, 2]]), "erasing touched the painted layer")
    time.sleep(1.0)
    after_erase = person_save(TILES)
    handoff_require(after_erase != baseline, "the live paint and erase did not change the saved scene")
    # One step at a time back to the original cells and the original saved bytes.
    live("editor_undo", {"scene": TILES})
    handoff_require(cells("Ground") == ground_before and cells("Empty") == sorted(empty_before + [[2, 2]]),
                    "undoing the erase did not bring the erased cells back (or touched the painted layer)")
    live("editor_undo", {"scene": TILES})
    handoff_require(cells("Ground") == ground_before and cells("Empty") == empty_before, "undoing the paint did not take the painted cell away")
    same(live_tile_bytes(person_save(TILES)), live_tile_bytes(baseline), "undoing the paint and the erase did not restore the scene bytes")
    # Redo both: the saved bytes are the ones after the erase, and they settle: closing, reopening and saving writes the same.
    live("editor_redo", {"scene": TILES})
    live("editor_redo", {"scene": TILES})
    redone = person_save(TILES)
    same(live_tile_bytes(redone), live_tile_bytes(after_erase), "redoing the paint and the erase did not restore the edited scene bytes")
    after_erase = redone  # What is on disk now: the settle checks below compare with it.
    hooks.close_scene(TILES)
    hooks.open_scene(TILES)
    same(person_save(TILES), after_erase, "erased cells did not settle cleanly on the person's save")
    hooks.close_scene(TILES)
    hooks.open_scene(TILES)
    edit(TILES, "tilemap_paint", {"scene": TILES, "node": "Ground", "tool": "paint", "points": [[0, 0], [3, 0]], "erase": True}, 1)
    live("editor_undo", {"scene": TILES})
    same(person_save(TILES), after_erase, "undoing an erase did not leave the scene as it was")

    # --- Animation keys on a built-in Animation.
    handoff_require(hooks.open_scene(KEYS).get("open") is True, "the animation scene did not open")
    base = {"scene": KEYS, "player": "Player", "animation": "walk"}
    baseline = settled(KEYS)
    # The person's Animation panel is not showing the player yet. Opening the animation applies its pose to the scene's
    # nodes, which no undo step takes back, so a live key edit refuses before it changes anything.
    keys_history = session.history_of(KEYS)
    for tool, arguments in (("animation_key_insert", {**base, "nodes": ["Sprite"], "property": "position", "time": 0.0625, "reset": False}),
                            ("animation_key_move", {**base, "keys": [{"track": 0, "time": 0.25}], "offset": 0.125}),
                            ("animation_key_delete", {**base, "keys": [{"track": 0, "time": 0.25}]})):
        session.refused(tool, arguments, "not_ready", "animation_panel_untargeted")
    handoff_require(session.history_of(KEYS) == keys_history, "a refused animation call changed the scene's history")
    same(person_save(KEYS), baseline, "a refused animation call applied a pose or changed the scene")
    # The person opens the animation in the panel (the editor applies its pose, as it does for a person); that is the baseline.
    opened = hooks.open_animation(KEYS, "Player", "walk")
    handoff_require(opened.get("animation") == "walk" and opened.get("assigned") == "walk", "the person's Animation panel did not open the animation: " + str(opened.get("error")))
    baseline = settled(KEYS)
    # Pinning the panel to Player and asking to edit a second AnimationPlayer must still refuse as animation_panel_untargeted
    # (not pinned), leaving history and the scene untouched.
    dup = live("node_duplicate", {"scene": KEYS, "nodes": ["Player"]})
    other_player = dup["result"]["duplicates"][0]
    handoff_require(other_player and other_player != "Player", "duplicating Player in keys.tscn did not return a second player")
    dup_baseline = person_save(KEYS)
    pinned = hooks.open_animation(KEYS, "Player", "walk", pin=True)
    handoff_require(pinned.get("pinned") is True, "the Animation panel pin toggle did not engage: " + str(pinned.get("error")))
    try:
        pin_history = session.history_of(KEYS)
        session.refused("animation_key_insert", {"scene": KEYS, "player": other_player, "animation": "walk", "nodes": ["Sprite"], "property": "position", "time": 0.0625, "reset": False},
                        "not_ready", "animation_panel_untargeted")
        handoff_require(session.history_of(KEYS) == pin_history, "a pinned-panel animation refusal changed history")
        same(person_save(KEYS), dup_baseline, "a pinned-panel animation refusal changed the scene or the duplicated player")
    finally:
        unpinned = hooks.open_animation(KEYS, "Player", "walk", pin=False)
        handoff_require(unpinned.get("pinned") is False, "the Animation panel pin toggle did not clear")
    live("editor_undo", {"scene": KEYS})
    same(person_save(KEYS), baseline, "undoing the temporary second player did not restore the animation scene")
    quiet = live_cache(project)
    edit(KEYS, "animation_key_insert", {**base, "nodes": ["Sprite"], "property": "position", "time": 0.125, "reset": False}, 1)
    time.sleep(1.5)
    changed = live_cache_changes(quiet, live_cache(project))
    handoff_require(not changed, "a live animation edit changed the editor's cache folder: " + ", ".join(changed[:5]))
    inserted = person_save(KEYS)
    handoff_require(b"0.125" in inserted, "the live key did not land in the scene the person saved")
    edit(KEYS, "animation_key_move", {**base, "keys": [{"track": 0, "time": 0.125}], "offset": 0.125}, 2)
    moved = person_save(KEYS)
    handoff_require(b"0.125" not in moved and moved != inserted, "the live key move did not land in the scene")
    edit(KEYS, "animation_key_delete", {**base, "keys": [{"track": 0, "time": 0.25}]}, 3)
    same(person_save(KEYS), baseline, "deleting the moved key did not leave the scene as it was")
    # Stepping undo takes the three actions back one by one to exactly the baseline the person had before the first live edit.
    live("editor_undo", {"scene": KEYS})
    same(person_save(KEYS), moved, "undoing the delete did not bring the moved key back")
    live("editor_undo", {"scene": KEYS})
    same(person_save(KEYS), inserted, "undoing the move did not bring the inserted key back")
    live("editor_undo", {"scene": KEYS})
    same(person_save(KEYS), baseline, "undoing the key edits did not restore the scene bytes")

    # --- SpriteFrames built into a scene.
    handoff_require(hooks.open_scene(SPRITES).get("open") is True, "the sprite scene did not open")
    baseline = settled(SPRITES)
    edit(SPRITES, "sprite_frames_animation_add", {"scene": SPRITES, "node": ".", "name": "liveanim"}, 1)
    handoff_require(b"liveanim" in person_save(SPRITES), "the live animation did not land in the scene the person saved")
    live("editor_undo", {"scene": SPRITES})
    same(person_save(SPRITES), baseline, "undoing the animation did not restore the scene bytes")
    edit(SPRITES, "sprite_frames_add_from_sheet", {"scene": SPRITES, "node": ".", "animation": "walk", "sheet": "res://sheet.png", "h": 4, "v": 2}, 1)
    handoff_require(person_save(SPRITES) != baseline, "the live frames did not land in the scene the person saved")
    live("editor_undo", {"scene": SPRITES})
    same(person_save(SPRITES), baseline, "undoing the sheet frames did not restore the scene bytes")
    for scene in (SPRITES, KEYS, TILES):
        hooks.close_scene(scene)
    hooks.open_scene(SCENE)
    handoff_require(session.call_status()["current_scene"] == SCENE, "the person's tab did not return")


def live_rah_scenario(harness: LiveHarness) -> None:
    """The RAH person editor: live edits that never save, refusals that change nothing, and the handoff beside them."""
    session = LiveSession(harness)
    call, hooks, main = harness.call, harness.hooks, session.main
    live, refused, read = session.live, session.refused, session.read

    hello = harness.hello()
    handoff_require(hello.get("rah_build") is True and hello.get("bridge_version") == "0.4.0"
                    and isinstance(hello.get("live"), dict) and hello["live"].get("api") == 1
                    and hello["live"].get("rah_version") and hello["live"].get("patch_series"),
                    "bridge hello lacks live mode")
    info = call("host_info")
    handoff_require(info.get("live_api") == 1 and hello["live"]["rah_version"] == info.get("rah_version")
                    and hello["live"]["patch_series"] == info.get("patch_series"),
                    "bridge and sandbox disagree about the RAH build")
    status = call("live_status")
    handoff_require(status.get("supported") is True and status.get("bridge", {}).get("live") is True
                    and set(status.get("tools", [])) == LIVE_TOOLS, "live_status tools differ")
    if status.get("current_scene") is None:
        refused("node_add", {"scene": SCENE, "type": "Node2D"}, "not_open", "no_scene")

    # The person opens the scene and saves it once, so every later byte comparison starts from the editor's own format.
    start = hooks.open_scene(SCENE)
    original = start.get("properties")
    handoff_require(isinstance(original, dict) and original, "person scene did not open")
    saved = hooks.save_scene(SCENE)
    handoff_require(saved.get("saved") is True, "baseline save failed")
    baseline = main.read_bytes()
    project, workspace = protocol_snapshot(harness.project), protocol_snapshot(harness.workspace)
    status = call("live_status")
    handoff_require(status.get("current_scene") == SCENE and status.get("scene_history", {}).get("unsaved") is False
                    and [s for s in status["open_scenes"] if s.get("current")] == [
                        {"path": SCENE, "current": True, "unsaved": False}], "live_status scene state differs")
    global_before = session.history()["global"]
    base_actions = len(session.history()["actions"])

    # --- Edits: one action each, the scene unsaved, no file written, the workspace untouched. The project's files and the
    # editor's own cache (.godot) are watched across the calls and the frames after them.
    cache_before = live_cache(harness.project)
    ops = live_edit_ops(session)
    for index, (tool, arguments) in enumerate(ops):
        reply = live(tool, arguments)
        info = reply["live"]
        handoff_require(info.get("changed") is True and info.get("history") == "scene" and info.get("scene") == SCENE
                        and isinstance(info.get("history_id"), (int, float)) and info.get("action"), "live edit report differs: " + tool)
        handoff_require(info.get("version_after") == info.get("version_before") + 1, "a live edit made more than one undo action: " + tool)
        handoff_require(info.get("unsaved") is True, "a live edit left the scene looking saved: " + tool)
        handoff_require("transaction" not in reply["result"], "a live call opened a workspace transaction")
        live_actions(session, base_actions + index + 1, base_actions + index, True, global_before)
        handoff_require(main.read_bytes() == baseline, "a live edit wrote the scene file")
        if tool == "node_set_property" and arguments["node"] == "Label":
            handoff_require(read("node_get_property", {"scene": SCENE, "node": "Label", "property": "text"}).get("value") == "live text",
                            "a live read does not see the live edit")
        if tool == "node_duplicate":
            duplicate = reply["result"]["duplicates"][0]
    reply = live("node_delete", {"scene": SCENE, "nodes": [duplicate]})
    handoff_require(reply["live"].get("changed") is True, "live delete did not change the scene")
    count = len(ops) + 1
    live_actions(session, base_actions + count, base_actions + count - 1, True, global_before)
    handoff_require(protocol_snapshot(harness.project) == project and protocol_snapshot(harness.workspace) == workspace,
                    "live edits changed project or workspace files")
    edited = hooks.open_scene(SCENE)["properties"]
    handoff_require(edited != original and "LiveB" in edited and edited["Label"]["text"] == "live text", "live state differs from the edits")
    status = call("live_status")
    handoff_require(status["scene_history"]["unsaved"] is True and status["open_scenes"][0]["unsaved"] is True,
                    "live_status does not report the unsaved scene")
    handoff_require(not call("handoff_prepare").get("changes"), "live edits reached the sandbox workspace")

    # --- Undo ladder, one step at a time, back to the exact original state.
    for step in range(count):
        reply = live("editor_undo", {"scene": SCENE})
        handoff_require(reply["live"].get("changed") is True, "live undo did not change the scene")
        live_actions(session, base_actions + count, base_actions + count - 2 - step, step < count - 1, global_before)
    handoff_require(hooks.open_scene(SCENE)["properties"] == original, "undoing every live edit did not restore the scene")
    refused("editor_undo", {"scene": SCENE}, "no_history")
    handoff_require(main.read_bytes() == baseline, "live undo wrote the scene file")
    for step in range(count):
        live("editor_redo", {"scene": SCENE})
    handoff_require(hooks.open_scene(SCENE)["properties"] == edited, "redo did not restore the live edits")
    for step in range(count):
        live("editor_undo", {"scene": SCENE})
    time.sleep(2.0)  # Later frames: whatever the editor writes after an edit (cache, layout) would show by now.
    handoff_require(protocol_snapshot(harness.project) == project, "live edits and undo changed project files")
    changed = live_cache_changes(cache_before, live_cache(harness.project))
    handoff_require(not changed, "live edits changed the editor's cache folder: " + ", ".join(changed[:5]))
    handoff_require(hooks.save_scene(SCENE).get("saved") is True and main.read_bytes() == baseline,
                    "the person's save after redo and undo differs from the baseline bytes")

    # --- A live edit the person saves, then takes back and saves again.
    live("node_add", {"scene": SCENE, "parent": ".", "type": "Node2D", "name": "LiveSaved"})
    saved = hooks.save_scene(SCENE)
    handoff_require(saved.get("saved") is True and saved.get("unsaved") is False and main.read_bytes() != baseline,
                    "the person's save did not keep the live edit")
    handoff_require(session.history()["unsaved"] is False, "a saved live edit is still unsaved")
    live("editor_undo", {"scene": SCENE})
    handoff_require(session.history()["unsaved"] is True, "undoing a saved edit is not unsaved")
    handoff_require(hooks.save_scene(SCENE).get("saved") is True and main.read_bytes() == baseline,
                    "undo and save did not restore the baseline bytes")
    project = protocol_snapshot(harness.project)

    # --- Refusals: nothing in the project, the workspace or the history may change.
    def refuse(tool, arguments, code, reason, **kwargs):
        return session.unchanged(lambda: refused(tool, arguments, code, reason, **kwargs))

    refuse("node_add", {"scene": SCENE, "type": "Node2D", "save": True}, "unsupported", "save")
    refuse("node_set_property", {"scene": SCENE, "node": "Label", "property": "text", "value": "x", "save": True}, "unsupported", "save")
    refuse("scene_save", {"path": SCENE}, "unsupported", "save")
    refuse("file_move", {"paths": ["res://art/dot.png"], "to": "res://art2"}, "unsupported", "files")
    refuse("node_save_branch", {"scene": SCENE, "node": "Pickup", "path": "res://pickup.tscn"}, "unsupported", "files")
    refuse("settings_set", {"key": "application/config/description", "value": "x"}, "unsupported", "files")
    for tool, arguments in LIVE_PROJECT_CODE.items():
        refuse(tool, arguments, "unsupported", "project_code")
    refuse("node_attach_script", {"scene": SCENE, "nodes": ["Label"], "new_script": "res://made.gd"}, "unsupported", "project_code")
    # Script validation parses and preloads project scripts, so it stays in the sandbox, with or without source text.
    refuse("script_validate", {"source": "extends Node\n", "path": "res://main.gd"}, "unsupported", "project_code")
    for tool, (reason, arguments) in LIVE_ADAPTER_TOOLS.items():
        refuse(tool, arguments, "unsupported", reason)
    # Class documentation answers for built-in classes only: a project's script class would load its script.
    refuse("class_docs", {"class": "FixtureStats"}, "unsupported", "project_code")
    handoff_require(read("class_docs", {"class": "Node2D"}).get("class") == "Node2D", "live class_docs does not answer for a built-in class")
    handoff_require(not read("class_docs", {"search": "FixtureStats"}).get("classes"), "live class_docs lists a project script class")
    # Copying a scene instance asks the resource loader for the scene file.
    refuse("node_duplicate", {"scene": SCENE, "nodes": ["Player"]}, "unsupported", "project_code")
    refuse("resource_set_property", {"path": "res://data/stats.tres", "property": "resource_name", "value": "x"}, "unsupported", "external_resource")
    refuse("editor_undo", {"scene": SCENE, "resource": "res://data/stats.tres"}, "unsupported", "resource_history")
    refuse("game_run", {}, "unsupported", "not_live")
    refuse("handoff_apply", {}, "unsupported", "not_live")
    refuse("live_call", {"tool": "node_add"}, "unsupported", "not_live")
    refuse("host_info", {}, "unsupported", "not_live")
    refuse("no_such_tool", {}, "unsupported", "not_live")
    # The editor refuses on its own too, whatever the sandbox forwarded.
    for tool, arguments, reason in (("file_move", {"paths": ["res://art/dot.png"], "to": "res://art2"}, "files"),
                                    ("scene_save", {"path": SCENE}, "save"), ("game_run", {}, "not_live"),
                                    ("host_info", {}, "not_live"), ("config_warnings", {"path": SCENE}, "project_code"),
                                    ("script_validate", {"source": "extends Node\n"}, "project_code"),
                                    ("class_docs", {"class": "FixtureStats"}, "project_code"),
                                    ("node_duplicate", {"scene": SCENE, "nodes": ["Player"]}, "project_code"),
                                    ("node_attach_script", {"scene": SCENE, "nodes": ["Label"], "script": "res://main.gd"}, "project_code"),
                                    *((tool, arguments, reason) for tool, (reason, arguments) in LIVE_ADAPTER_TOOLS.items())):
        data = session.check_envelope(*session.envelope(tool, arguments))
        handoff_require(data["ok"] is False and data["details"].get("code") == "unsupported"
                        and data["details"].get("reason") == reason, "the editor accepted a refused tool: " + tool)
    data = session.check_envelope(*session.envelope("node_add", {"scene": SCENE, "type": "Node2D", "save": True}))
    handoff_require(data["ok"] is False and data["details"].get("reason") == "save", "the editor accepted save true")
    # Nested schema failures are tool errors, never JSON-RPC errors.
    details = session.unchanged(lambda: refused("node_add", {}, "bad_argument", None))
    handoff_require(details.get("reason") == "schema", "nested schema failure reason differs")
    data = session.check_envelope(*session.envelope("node_add", {}))
    handoff_require(data["ok"] is False and data.get("protocol_error") is True, "the editor did not flag a schema failure")

    # A scene that is not open is neither opened nor edited.
    open_before = [s["path"] for s in call("live_status")["open_scenes"]]
    details = refuse("node_add", {"scene": OTHER_SCENE, "type": "Node2D"}, "not_open", "not_open")
    handoff_require([s["path"] for s in call("live_status")["open_scenes"]] == open_before, "a refused live call opened a scene")
    # A scene open in another tab is not the current tab.
    hooks.open_scene(OTHER_SCENE)
    try:
        details = refuse("node_add", {"scene": SCENE, "type": "Node2D"}, "not_open", "not_current")
        handoff_require(details.get("current") == OTHER_SCENE, "the refusal does not name the current scene")
        refuse("editor_undo", {"scene": SCENE}, "not_open", "not_current")
        handoff_require(call("live_status")["current_scene"] == OTHER_SCENE, "a refused live call switched tabs")
    finally:
        hooks.open_scene(SCENE)
    handoff_require(call("live_status")["current_scene"] == SCENE, "the person's tab did not return")

    # A busy editor refuses, and works again afterwards.
    # (The hook makes every live call busy, reads too, so the history is compared around it, not inside it.)
    before_busy, busy_files = session.history(), protocol_snapshot(harness.project)
    hooks.live_busy(True)
    try:
        refused("node_add", {"scene": SCENE, "type": "Node2D"}, "busy", "test")
        refused("editor_history", {"scene": SCENE}, "busy", "test")
    finally:
        hooks.live_busy(False)
    handoff_require(session.history() == before_busy and protocol_snapshot(harness.project) == busy_files, "a busy refusal changed the editor")
    live("node_add", {"scene": SCENE, "parent": ".", "type": "Node2D", "name": "LiveAfterBusy"})
    live("editor_undo", {"scene": SCENE})

    # The editor's own idle check sees what the bridge's flag never does: a modal dialog, and a text field with the focus in a
    # floating window. The bridge's test flag stays off; reads are not held back.
    for kind, reason in (("dialog", "dialog"), ("text", "text_focus")):
        shown = hooks.live_native_busy(kind)
        handoff_require(shown.get("visible") is True, "the %s test window did not show" % kind)
        try:
            session.unchanged(lambda: refused("node_add", {"scene": SCENE, "type": "Node2D"}, "busy", reason))
            session.unchanged(lambda: refused("node_set_property", {"scene": SCENE, "node": "Label", "property": "text", "value": "busy"}, "busy", reason))
            read("scene_list_open")
        finally:
            hooks.live_native_busy("clear")
        live("node_add", {"scene": SCENE, "parent": ".", "type": "Node2D", "name": "LiveAfterNative"})
        live("editor_undo", {"scene": SCENE})

    # --- Live mode never runs project code and never loads from disk: values that would load or build an object, a
    # script class, a file that is not already loaded, and a scene that holds a @tool script are all refused, and
    # nothing changes.
    refuse("node_set_property", {"scene": SCENE, "node": "Label", "property": "position", "value": {"type": "Object", "text": "Object(Node)"}},
           "unsupported", "object_value")
    refuse("node_set_property", {"scene": SCENE, "node": "Pickup/Sprite", "property": "texture", "value": {"resource": "res://art/dot.png"}},
           "unsupported", "object_value")
    refuse("node_set_property", {"scene": SCENE, "node": "Pickup/Sprite", "property": "texture", "value": {"new": "GradientTexture2D"}},
           "unsupported", "object_value")
    refuse("node_add", {"scene": SCENE, "parent": ".", "type": "RAHFixtureHero", "name": "ScriptClass"}, "unsupported", "project_code")
    refuse("node_change_type", {"scene": SCENE, "nodes": ["Label"], "type": "RAHFixtureHero"}, "unsupported", "project_code")
    refuse("scene_read", {"path": "res://never_loaded.tscn"}, "unsupported", "not_cached")
    refuse("tileset_info", {"path": "res://ground.tres"}, "unsupported", "external_resource")
    hooks.open_scene(TOOL_SCENE)
    try:
        handoff_require(call("live_status").get("current_scene") == TOOL_SCENE, "the @tool scene did not become current")
        refuse("node_add", {"scene": TOOL_SCENE, "parent": ".", "type": "Node2D", "name": "NoTool"}, "unsupported", "project_code")
        refuse("node_set_property", {"scene": TOOL_SCENE, "node": "Label", "property": "text", "value": "no"}, "unsupported", "project_code")
        refuse("node_get_property", {"scene": TOOL_SCENE, "node": "Label", "property": "text"}, "unsupported", "project_code")
        refuse("property_list", {"scene": TOOL_SCENE, "node": "Label"}, "unsupported", "project_code")
        refuse("editor_undo", {"scene": TOOL_SCENE}, "unsupported", "project_code")
        read("project_info")
    finally:
        hooks.close_scene(TOOL_SCENE)
        hooks.open_scene(SCENE)
    handoff_require(call("live_status")["current_scene"] == SCENE, "the person's tab did not return")

    # --- Authentication: bearer token, no Origin, headers checked before any body.
    for endpoint in ("live/call", "live/status"):
        code, _ = harness.bridge(endpoint, {}, token="invalid")
        handoff_require(code == 401, "bridge accepted a bad token on " + endpoint)
        code, _ = harness.raw(endpoint, {}, token=None)
        handoff_require(code == 401, "bridge accepted a missing token on " + endpoint)
        code, _ = harness.raw(endpoint, {}, token=harness.token, origin=True)
        handoff_require(code == 403, "bridge accepted an Origin header on " + endpoint)
    harness.header_auth("live/call")
    harness.oversized("live/call")

    # --- Versions: a different Redot release is refused by the sandbox and by the editor.
    release = dict(hello["version_info"])
    release["major"] = int(release.get("major", 0)) + 1
    before_release, release_files = session.history(), protocol_snapshot(harness.project)
    hooks.version_override(release)
    try:
        refused("node_add", {"scene": SCENE, "type": "Node2D"}, "version_mismatch", "redot_version")
        handoff_require(call("live_status").get("supported") is False, "live_status ignored the version mismatch")
    finally:
        hooks.version_override(hello["version_info"])
    hooks.version_override(release)
    try:
        body = {"call_id": "gate-version", "tool": "node_add", "arguments": {"scene": SCENE, "type": "Node2D"},
                "version_info": hello["version_info"]}
        code, data = harness.bridge("live/call", body)
        data = session.check_envelope(code, data)
        handoff_require(data["ok"] is False and data["details"].get("code") == "version_mismatch", "the editor ignored a version mismatch")
    finally:
        hooks.version_override(hello["version_info"])
    handoff_require(session.history() == before_release and protocol_snapshot(harness.project) == release_files,
                    "a version mismatch changed the editor")
    # The editor holds every POST to the whole contract before it looks up a replay or dispatches: Redot release (whole
    # numbers only), live API and RAH build, on the status request as on the call.
    release_info = dict(hello["version_info"])
    contract_cases = (
        ("a fractional major", {"version_info": {**release_info, "major": float(release_info["major"]) + 0.5}}, "redot_version"),
        ("a fractional patch", {"version_info": {**release_info, "patch": float(release_info["patch"]) + 0.5}}, "redot_version"),
        ("no version information", {"version_info": None}, "redot_version"),
        ("another status", {"version_info": {**release_info, "status": "other"}}, "redot_version"),
        ("another live api", {"live_api": 2}, "live_api"),
        ("a fractional live api", {"live_api": 1.5}, "live_api"),
        ("no live api", {"live_api": None}, "live_api"),
        ("another RAH version", {"rah_version": "0.0.0-other"}, "rah_version"),
        ("another patch series", {"patch_series": "0000000000000000"}, "rah_version"),
    )
    for endpoint, extra in (("live/call", {"call_id": "gate-contract", "tool": "guide", "arguments": {}}), ("live/status", {})):
        for label, change, reason in contract_cases:
            data = session.check_envelope(*harness.bridge(endpoint, {**extra, **session.contract(**change)}))
            handoff_require(data["ok"] is False and data["details"].get("code") == "version_mismatch" and data["details"].get("reason") == reason,
                            "the editor accepted " + label + " on " + endpoint)
        # Whole numbers sent as floats are the same numbers.
        as_floats = {**release_info, "major": float(release_info["major"]), "minor": float(release_info["minor"]), "patch": float(release_info["patch"])}
        data = session.check_envelope(*harness.bridge(endpoint, {**extra, **session.contract(version_info=as_floats)}))
        handoff_require(data["ok"] is True, "the editor refused whole numbers sent as floats on " + endpoint)
    # A recorded call_id is not answered to a request that is not this editor's contract.
    data = session.check_envelope(*harness.bridge("live/call", {"call_id": "gate-contract", "tool": "guide", "arguments": {},
                                                                **session.contract(live_api=2)}))
    handoff_require(data["ok"] is False and data["details"].get("code") == "version_mismatch", "a replay was answered across the contract")

    # --- Another RAH build, an older bridge or stock Redot never receives a live request.
    def fake_refusal(code, reason):
        def check():
            refused("node_add", {"scene": SCENE, "type": "Node2D"}, code, reason)
            fake_status = call("live_status")
            handoff_require(fake_status.get("supported") is False and fake_status.get("reason") == reason,
                            "live_status supported a bridge that cannot run live calls")
        return check

    for kind, code, reason in (("other_build", "version_mismatch", "rah_version"), ("old_bridge", "unsupported", "bridge_version"),
                               ("stock", "unsupported", "stock_editor")):
        seen = harness.fake_bridge(kind, fake_refusal(code, reason))
        handoff_require(seen and all(path == "/v1/hello" for path in seen), "a request reached a bridge that cannot run live calls: " + kind)

    # A bridge that passes the sandbox's checks and then refuses on its own (a different release it sees in the request)
    # has its reason passed on by live_status as by live_call, never turned into bridge_unavailable.
    def structured_refusal():
        refused("node_add", {"scene": SCENE, "type": "Node2D"}, "version_mismatch", "redot_version")
        try:
            details = call("live_status", expected_error="version_mismatch")
        except HandoffFailure:
            raise HandoffFailure("live_status did not pass on the editor's version_mismatch") from None
        handoff_require(details.get("reason") == "redot_version", "live_status lost the editor's version_mismatch reason")

    seen = harness.fake_bridge("mismatch", structured_refusal)
    handoff_require("/v1/live/status" in seen and "/v1/live/call" in seen, "the sandbox did not ask the bridge that answers version_mismatch")

    # --- Idempotency, a lost response, and what the bridge says it knows.
    applied_before = session.history()["position"]
    hello = harness.hello()
    status = call("live_status")
    instance = status.get("bridge_instance_id")
    handoff_require(isinstance(instance, str) and instance and instance == hello["live"].get("bridge_instance_id")
                    and instance == hello.get("instance_id"), "the bridge instance id differs between hello and live_status")
    ring = status.get("ring", {})
    handoff_require(ring.get("capacity") == RING and whole(ring.get("latest_seq")) and whole(ring.get("oldest_seq")),
                    "live_status lacks the outcome ring's retention")
    first = live("node_add", {"scene": SCENE, "parent": ".", "type": "Node2D", "name": "LiveIdem"}, call_id="gate-idem-1")
    outcome = call("live_status", {"call_id": "gate-idem-1"}).get("outcome", {})
    handoff_require(outcome.get("found") is True, "live_status lost a recorded call")
    handoff_require(outcome.get("ok") is True and outcome.get("reply", {}).get("ok") is True and outcome.get("bridge_instance_id") == instance
                    and whole(outcome.get("seq")) and outcome.get("fingerprint"), "live_status's outcome lacks the recorded answer's fields")
    again = live("node_add", {"scene": SCENE, "parent": ".", "type": "Node2D", "name": "LiveIdem"}, call_id="gate-idem-1")
    handoff_require(again.get("replayed") is True and again["call_id"] == "gate-idem-1" and again["result"] == first["result"],
                    "a repeated call_id was not answered from the record")
    handoff_require(session.history()["position"] == applied_before + 1, "a repeated call_id edited twice")
    refused("node_add", {"scene": SCENE, "parent": ".", "type": "Node2D", "name": "Other"}, "conflict", "call_id_reused", call_id="gate-idem-1")
    later = call("live_status")["ring"]
    handoff_require(later["latest_seq"] > ring["latest_seq"] and later["oldest_seq"] >= 1, "the ring does not count calls")
    never = call("live_status", {"call_id": "gate-never-ran"}).get("outcome", {})
    handoff_require(never.get("found") is False and never.get("ambiguous") is True and never.get("status") == "unknown"
                    and never.get("evicted") is False, "live_status claimed to know a call it never saw")
    hooks.drop_response("call")
    details = refused("node_add", {"scene": SCENE, "parent": ".", "type": "Node2D", "name": "LiveLost"}, "unknown_outcome", call_id="gate-lost-1")
    handoff_require(details.get("call_id") == "gate-lost-1" and details.get("reconcile") == "live_status", "unknown_outcome lacks its call_id")
    outcome = call("live_status", {"call_id": "gate-lost-1"}).get("outcome", {})
    handoff_require(outcome.get("found") is True and outcome["reply"].get("ok") is True, "the lost call is not recorded")
    handoff_require(session.history()["position"] == applied_before + 2, "the lost call did not edit exactly once")
    retry = live("node_add", {"scene": SCENE, "parent": ".", "type": "Node2D", "name": "LiveLost"}, call_id="gate-lost-1")
    handoff_require(retry.get("replayed") is True and session.history()["position"] == applied_before + 2, "a retry repeated the lost edit")
    live("editor_undo", {"scene": SCENE})
    live("editor_undo", {"scene": SCENE})
    handoff_require(hooks.open_scene(SCENE)["properties"] == original, "the idempotency edits were not taken back")
    # A call that fails is recorded as well (a failure can still have changed the editor), and so is a lost failure.
    bad = {"scene": SCENE, "node": "Label", "property": "no_such_property", "value": 1}
    refused("node_set_property", bad, "bad_argument", call_id="gate-fail-1")
    outcome = call("live_status", {"call_id": "gate-fail-1"}).get("outcome", {})
    handoff_require(outcome.get("found") is True and outcome.get("ok") is False and outcome.get("code") == "bad_argument"
                    and "rolled_back" in outcome and outcome.get("reply", {}).get("ok") is False, "live_status did not record a failed call")
    before_lost = session.history()
    hooks.drop_response("call")
    refused("node_set_property", bad, "unknown_outcome", call_id="gate-fail-2")
    outcome = call("live_status", {"call_id": "gate-fail-2"}).get("outcome", {})
    handoff_require(outcome.get("found") is True and outcome.get("ok") is False and outcome.get("code") == "bad_argument",
                    "a failure whose answer was lost is not recorded")
    refused("node_set_property", bad, "bad_argument", call_id="gate-fail-2")
    refused("node_set_property", {**bad, "value": 2}, "conflict", "call_id_reused", call_id="gate-fail-2")
    handoff_require(session.history() == before_lost, "a recorded failure ran again")
    # A call's identity keeps every digit of a number: two close numbers under one call_id are two calls (never a replay of
    # the first), and the same number again is the recorded answer.
    close = {"scene": SCENE, "node": "Label", "property": "no_such_property"}
    before_close = session.history()
    for call_id, first_value, second_value in (("gate-close-1", 1.0000001, 1.0000002), ("gate-close-2", 0.1 + 0.2, 0.3),
                                               ("gate-close-3", 9007199254740991, 9007199254740990)):
        refused("node_set_property", {**close, "value": first_value}, "bad_argument", call_id=call_id)
        refused("node_set_property", {**close, "value": second_value}, "conflict", "call_id_reused", call_id=call_id)
        refused("node_set_property", {**close, "value": first_value}, "bad_argument", call_id=call_id)
    handoff_require(session.history() == before_close, "a close-number call changed the scene's history")
    # The ring keeps RING outcomes. A call id that left it is not "never ran": it is unknown, and a retry is refused.
    for number in range(RING + 1):
        data = session.check_envelope(*session.envelope("guide", {}, call_id="gate-ring-%d" % number))
        handoff_require(data["ok"] is True, "a read through the outcome ring failed")
    gone = call("live_status", {"call_id": "gate-ring-0"}).get("outcome", {})
    handoff_require(gone.get("found") is False and gone.get("ambiguous") is True and gone.get("status") == "unknown"
                    and gone.get("evicted") is True, "an evicted call id was not reported as unknown and evicted")
    data = session.check_envelope(*session.envelope("guide", {}, call_id="gate-ring-0"))
    handoff_require(data["ok"] is False and data["details"].get("code") == "conflict" and data["details"].get("reason") == "call_id_evicted",
                    "a retry of an evicted call id ran again")
    handoff_require(call("live_status", {"call_id": "gate-ring-%d" % RING}).get("outcome", {}).get("found") is True,
                    "the newest call id left the ring")
    kept = call("live_status")["ring"]
    handoff_require(kept["count"] == RING and kept["latest_seq"] - kept["oldest_seq"] + 1 == RING, "the ring's retention numbers differ")
    # An evicted id stays evicted for as long as the bridge runs, however many ids were evicted after it: push more than 4,096
    # more calls through the ring, and the first ids to leave it are refused as before, never run a second time.
    contract = session.contract()
    for number in range(FLOOD):
        code, data = harness.raw("live/call", {"call_id": "gate-flood-%d" % number, "tool": "scene_list_open", "arguments": {}, **contract},
                                 token=harness.token)
        handoff_require(code == 200 and data.get("ok") is True, "a read pushed through the outcome ring failed")
    for call_id in ("gate-idem-1", "gate-ring-0", "gate-ring-1", "gate-flood-0"):
        data = session.check_envelope(*session.envelope("guide", {}, call_id=call_id))
        handoff_require(data["ok"] is False and data["details"].get("code") == "conflict" and data["details"].get("reason") == "call_id_evicted",
                        "an id evicted more than 4,096 calls ago ran again: " + call_id)
        gone = call("live_status", {"call_id": call_id}).get("outcome", {})
        handoff_require(gone.get("found") is False and gone.get("evicted") is True, "an id evicted long ago is not reported evicted: " + call_id)
    kept = call("live_status")["ring"]
    handoff_require(kept["count"] == RING and kept["latest_seq"] - kept["oldest_seq"] + 1 == RING, "the ring's retention numbers differ after the flood")

    # --- The person's own action is theirs: live undo refuses it, and may undo only what is live above it.
    marked = hooks.mark_unsaved(SCENE)
    handoff_require(marked.get("unsaved") is True, "person action did not mark the scene unsaved")
    history = session.history()
    handoff_require(history["actions"][int(history["position"])] == "RAH bridge test edit", "person action is not on top of the history")
    details = refuse("editor_undo", {"scene": SCENE}, "conflict", "person_action")
    handoff_require(details.get("action") == "RAH bridge test edit", "the refusal does not name the person's action")
    refuse("editor_redo", {"scene": SCENE}, "no_history", None)
    live("node_add", {"scene": SCENE, "parent": ".", "type": "Node2D", "name": "LiveAbove"})
    live("editor_undo", {"scene": SCENE})
    refuse("editor_undo", {"scene": SCENE}, "conflict", "person_action")
    # Redo steps a live call made (and undid) may be replaced by a new live edit.
    live("node_add", {"scene": SCENE, "parent": ".", "type": "Node2D", "name": "LiveReplace"})
    live("editor_undo", {"scene": SCENE})

    # --- The person's undone edit is never erased: a live write is refused up front, before anything changes.
    before_undo = session.history()
    pressed = hooks.person_undo()
    handoff_require(pressed.get("pressed") == "Undo", "the person's undo was not pressed: " + str(pressed.get("detail")))
    undone = session.history()
    handoff_require(undone["position"] == before_undo["position"] - 1, "the person's undo did not land")
    details = refuse("node_add", {"scene": SCENE, "parent": ".", "type": "Node2D", "name": "LiveRefused"}, "conflict", "redo_stack_present")
    handoff_require(details.get("history") in ("scene", "global"), "the refusal does not name the history that holds the redo step")
    refuse("node_set_property", {"scene": SCENE, "node": "Label", "property": "text", "value": "refused"}, "conflict", "redo_stack_present")
    refuse("editor_redo", {"scene": SCENE}, "conflict", "person_action")
    refuse("editor_undo", {"scene": SCENE}, "no_history", None)
    handoff_require(session.history() == undone, "a refused live edit changed the person's redo history")
    hooks.person_redo()
    handoff_require(session.history()["position"] == before_undo["position"], "the person's redo steps were lost to a refused live edit")
    # The live redo step that was left is the person's now, too: the editor saw the person's undo and redo.
    refuse("node_add", {"scene": SCENE, "parent": ".", "type": "Node2D", "name": "LiveRefusedAfterRedo"}, "conflict", "redo_stack_present")
    refuse("editor_undo", {"scene": SCENE}, "conflict", "person_action")
    hooks.close_scene(SCENE)
    hooks.open_scene(SCENE)
    handoff_require(main.read_bytes() == baseline and session.history()["unsaved"] is False, "the person's edit reached the disk")

    # --- An Inspector edit that merges into a live action leaves the stack and the version where they were; the merged
    # action is the person's now, and neither live undo nor live redo may step it.
    hooks.inspect_node(SCENE, "Label")
    time.sleep(1.5)  # The Inspector builds its property editors on a later frame.
    start = session.history()
    merged = hooks.inspector_merge(SCENE, "Label", "text", "live merged", "person merged")
    handoff_require(merged.get("inspector_edited") is True and merged.get("live", {}).get("ok") is True and merged.get("value") == "person merged",
                    "the Inspector merge did not run")
    after_merge = session.history()
    handoff_require(len(after_merge["actions"]) == len(start["actions"]) + 1 and after_merge["position"] == start["position"] + 1,
                    "the person's Inspector edit did not merge into the live action")
    handoff_require(read("node_get_property", {"scene": SCENE, "node": "Label", "property": "text"}).get("value") == "person merged",
                    "the merged edit is not in the scene")
    refuse("editor_undo", {"scene": SCENE, "save": False}, "conflict", "person_action")
    refuse("editor_redo", {"scene": SCENE, "save": False}, "no_history", None)
    handoff_require(session.history() == after_merge and read("node_get_property", {"scene": SCENE, "node": "Label", "property": "text"}).get("value") == "person merged",
                    "a refused live undo changed the merged edit")
    hooks.person_undo()
    handoff_require(read("node_get_property", {"scene": SCENE, "node": "Label", "property": "text"}).get("value") == "RAH fixture",
                    "the person's undo did not take the merged edit back")
    refuse("editor_redo", {"scene": SCENE, "save": False}, "conflict", "person_action")
    hooks.person_redo()
    handoff_require(read("node_get_property", {"scene": SCENE, "node": "Label", "property": "text"}).get("value") == "person merged",
                    "a refused live redo changed the merged edit")
    refuse("editor_undo", {"scene": SCENE, "save": False}, "conflict", "person_action")
    hooks.close_scene(SCENE)
    hooks.open_scene(SCENE)
    handoff_require(main.read_bytes() == baseline, "the merged edit reached the disk")

    # --- Built-in resources, animation keys, TileSet and cells (the real editor's person project holds those scenes).
    if harness.extras:
        live_extra_scenario(harness, session)
        project = protocol_snapshot(harness.project)

    # --- Handoff beside live: an unsaved live edit holds a handoff back, a clean scene takes it, live works after it.
    # (The person's save above rewrote main.tscn in the editor's own format, so the handoff uses a scene the person never saved.)
    hooks.open_scene(OTHER_SCENE)
    other_file, other_workspace = harness.project / "player" / "player.tscn", harness.workspace / "player" / "player.tscn"
    other_before = other_file.read_bytes()
    note = {"scene": OTHER_SCENE, "node": ".", "property": "editor_description", "value": "handoff after live"}
    call("node_set_property", note)
    prepared = call("handoff_prepare")
    handoff_require(any(row.get("path") == OTHER_SCENE for row in prepared.get("changes", [])), "the workspace edit is not pending")
    live("node_add", {"scene": OTHER_SCENE, "parent": ".", "type": "Node2D", "name": "LiveHold"})
    held = call("handoff_apply")
    handoff_require(held.get("status") == "refused" and any(row.get("reason") == "unsaved" for row in held.get("refused", [])),
                    "a handoff did not wait for the person to save the live edit")
    handoff_require(other_file.read_bytes() == other_before, "a refused handoff changed the scene")
    live("editor_undo", {"scene": OTHER_SCENE})

    def probe():
        data = session.check_envelope(*session.envelope("node_add", {"scene": OTHER_SCENE, "type": "Node2D"}))
        handoff_require(data["ok"] is False and data["details"].get("code") == "busy"
                        and data["details"].get("reason") == "handoff_finishing", "a live call ran while a handoff finished")
        code, data = harness.bridge("live/status", session.contract())
        handoff_require(code == 200 and data.get("ok") is True, "live/status is not answered while a handoff finishes")
        return True

    status_text, probed = harness.during_apply(probe)
    handoff_require(probed is True and status_text in ("applied", "applied_with_warnings"), "the handoff did not apply")
    handoff_require(other_file.read_bytes() == other_workspace.read_bytes() != other_before, "handoff bytes differ from the workspace")
    handoff_require(read("node_get_property", {"scene": OTHER_SCENE, "node": ".", "property": "editor_description"}).get("value") == "handoff after live",
                    "the person's scene did not reload after the handoff")
    live("node_add", {"scene": OTHER_SCENE, "parent": ".", "type": "Node2D", "name": "LiveAfterHandoff"})
    live("editor_undo", {"scene": OTHER_SCENE})
    restore = [row for row in call("handoff_status").get("handoffs", []) if not row.get("reverted")]
    handoff_require(restore, "the handoff left no restore point")
    call("handoff_revert", {"restore_id": restore[-1]["restore_id"]})
    handoff_require(protocol_snapshot(harness.project) == project, "revert did not restore the project after live and handoff")
    hooks.open_scene(SCENE)

    # --- Isolation and the end of the editor.
    if harness.isolation:
        harness.isolation()
    harness.stop_person()
    try:
        harness.call("live_call", live_call_args("node_add", {"scene": SCENE, "type": "Node2D"}), expected_error="bridge_unavailable")
    except HandoffFailure:
        raise HandoffFailure("a live call to a stopped editor was not refused as bridge_unavailable") from None
    status = call("live_status")
    handoff_require(status.get("supported") is False and status["bridge"].get("found") is False, "live_status found a stopped editor")
    handoff_require(protocol_snapshot(harness.project) == project, "a call to a stopped editor changed files")
    # Both editors are gone now: the real user data is looked at again, after everything that could still write to it.
    if harness.after_exit:
        harness.after_exit()


def live_stock_scenario(harness: LiveHarness) -> None:
    """The stock person editor: no live endpoints, `unsupported`, and handoff exactly as before."""
    call, hooks = harness.call, harness.hooks
    hello = harness.hello()
    handoff_require(hello.get("rah_build") is False and "live" not in hello and hello.get("bridge_version") == "0.4.0",
                    "stock bridge hello differs")
    for endpoint in ("live/call", "live/status"):
        code, _ = harness.bridge(endpoint, {})
        handoff_require(code == 404, "stock bridge answers " + endpoint)
        code, _ = harness.raw(endpoint, {}, token=None)
        handoff_require(code == 401, "stock bridge answers " + endpoint + " without a token")
    status = call("live_status")
    handoff_require(status.get("supported") is False and status.get("bridge", {}).get("live") is False
                    and status.get("reason") == "stock_editor", "stock live_status differs")
    before = protocol_snapshot(harness.project)
    details = harness.call("live_call", live_call_args("node_add", {"scene": SCENE, "type": "Node2D"}), expected_error="unsupported")
    handoff_require(details.get("reason") == "stock_editor", "stock live_call reason differs")
    call("live_call", live_call_args("file_move", {}), expected_error="unsupported")
    seen = harness.fake_bridge("stock", lambda: harness.call("live_call", live_call_args("node_add", {"scene": SCENE, "type": "Node2D"}), expected_error="unsupported"))
    handoff_require(seen and all(path == "/v1/hello" for path in seen), "a request reached a stock bridge beyond hello")
    handoff_require(protocol_snapshot(harness.project) == before, "stock live calls changed files")
    # Handoff is the only way in, and it still works (stock Redot refuses a scene that is open in the editor).
    hooks.close_scene(SCENE)
    call("node_set_property", {"scene": SCENE, "node": "Label", "property": "text", "value": "stock handoff"})
    applied = call("handoff_apply")
    handoff_require(applied.get("status") == "applied" and applied.get("restore_id"), "stock handoff failed")
    handoff_require((harness.project / "main.tscn").read_bytes() == (harness.workspace / "main.tscn").read_bytes(), "stock handoff bytes differ")
    call("handoff_revert", {"restore_id": applied["restore_id"]})
    handoff_require(protocol_snapshot(harness.project) == before, "stock revert did not restore the project")
    if harness.isolation:
        harness.isolation()
    harness.stop_person()
    if harness.after_exit:
        harness.after_exit()


# --- Real editors ------------------------------------------------------------------------------


def live_fake_bridge(project: Path, bridge_file: Path, kind: str, action) -> list[str]:
    """Replace the discovery file with a listener that proves the token but cannot run live calls; return the paths it saw."""
    original = bridge_file.read_bytes()
    record_ = json.loads(original)
    seen: list[str] = []
    real = {}

    class Listener(http.server.BaseHTTPRequestHandler):
        def do_POST(self):
            seen.append(self.path)
            length = int(self.headers.get("Content-Length", "0"))
            body = json.loads(self.rfile.read(length) or b"{}") if length < 4096 else {}
            nonce = body.get("nonce", "")
            proof = hmac.new(record_["token"].encode(), nonce.encode(), hashlib.sha256).hexdigest()
            reply = {"version_info": real["hello"]["version_info"], "redot_version": real["hello"]["redot_version"],
                     "bridge_version": "0.4.0" if kind != "old_bridge" else "0.3.0", "rah_build": kind != "stock",
                     "project_id": record_["project_id"], "instance_id": "fake", "ready": True, "busy": False, "proof": proof}
            if kind == "other_build":
                reply["live"] = {"api": 1, "rah_version": "0.0.0-other", "patch_series": "0000000000000000"}
            if kind == "mismatch":
                reply["live"] = real["hello"]["live"]
                if self.path.startswith("/v1/live/"):
                    reply = {"ok": False, "error": "the sandbox and this editor differ in Redot release, live API or RAH build",
                             "details": {"code": "version_mismatch", "reason": "redot_version"}}
            payload = json.dumps(reply).encode()
            self.send_response(200)
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)

        def log_message(self, *args):
            pass

    code, real["hello"] = handoff_http(record_, "hello", {})
    handoff_require(code == 200, "bridge hello unavailable for the fake listener")
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Listener)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        record_fake = dict(record_)
        record_fake.update(port=server.server_port, pid=os.getpid())
        bridge_file.write_text(json.dumps(record_fake), encoding="utf-8")
        action()
    finally:
        bridge_file.write_bytes(original)
        server.shutdown()
        server.server_close()
        thread.join(timeout=5)
    return seen


def live_oversized(bridge: dict, endpoint: str) -> None:
    """An authorized request that announces more than 256 KiB is refused with 413 before its body is read."""
    with socket.create_connection(("127.0.0.1", bridge["port"]), timeout=5) as peer:
        peer.settimeout(5)
        peer.sendall(("POST /v1/%s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nAuthorization: Bearer %s\r\n"
                      "Content-Length: 300000\r\nContent-Type: application/json\r\n\r\n"
                      % (endpoint, bridge["port"], bridge["token"])).encode())
        response = b""
        while b"\r\n\r\n" not in response and len(response) < 16384:
            chunk = peer.recv(4096)
            if not chunk:
                break
            response += chunk
        handoff_require(response.startswith(b"HTTP/1.1 413"), "the live body limit did not refuse before reading")


def live_prepare(project: Path) -> None:
    """The RAH person's project: the fixture scene made safe for live edits, plus the scenes the extra checks use.

    The fixture's main scene holds a @tool script, which live mode refuses to touch (it would run project code). The copy
    in the person's project is the live-edit scene without that script; the original stays as tool_main.tscn so the
    refusal is exercised on the real fixture. The tile, animation and sprite scenes are copied from the fixtures that
    already carry them, never edited in place.
    """
    fixtures = REPO / "tests/fixtures"
    main = project / "main.tscn"
    text = main.read_text(encoding="utf-8")
    (project / "tool_main.tscn").write_text(text, encoding="utf-8", newline="\n")
    removals = (('[ext_resource type="Script" path="res://scripts/tool_warning.gd" id="4_tool"]\n', ""),
                ('[node name="Checker" type="Node" parent="."]\nscript = ExtResource("4_tool")\n\n', ""),
                ("load_steps=5", "load_steps=4"))
    for old, new in removals:
        text = text.replace(old, new)
    # Whatever the fixture's line endings, the replacements above must have found their lines.
    if "tool_warning" in text or "Checker" in text:
        text = text.replace("\r\n", "\n")
        for old, new in removals:
            text = text.replace(old, new)
    handoff_require("tool_warning" not in text and "Checker" not in text, "the fixture scene still holds its @tool script")
    main.write_text(text, encoding="utf-8", newline="\n")
    (project / "never_loaded.tscn").write_text('[gd_scene format=3]\n\n[node name="NeverLoaded" type="Node2D"]\n', encoding="utf-8", newline="\n")
    for folder, names in (("tiles", ("tiles.tscn", "tile_unit.tscn", "ground.tres", "half.tres", "tiles.png", "blank.png", "extra.png", "margin.png", "terrain.png")),
                          ("differential", ("keys.tscn",)), ("art2d", ("animated_unit.tscn", "sheet.png"))):
        for name in names:
            shutil.copyfile(fixtures / folder / name, project / name)
            if (fixtures / folder / (name + ".import")).is_file():
                shutil.copyfile(fixtures / folder / (name + ".import"), project / (name + ".import"))


def live_real_writes(roots: list[Path], since_ns: int) -> list[str]:
    """Files under the real user-data roots written since the case started (there must be none)."""
    found = []
    for root in roots:
        for base, _folders, files in os.walk(root):
            for name in files:
                path = Path(base) / name
                try:
                    if path.stat().st_mtime_ns >= since_ns:
                        found.append(path.relative_to(root).as_posix())
                except OSError:
                    continue
    return sorted(found)


def live_shutdown_leaks(real_roots: list[Path], since_ns: int, bridge_name: str) -> list[str]:
    """Both editors have exited: what they left in the real user-data roots (roaming and local). There must be nothing."""
    leaks = []
    for root in real_roots:
        if (root / "rah" / bridge_name).exists():
            leaks.append("the bridge file leaked to the real user data after shutdown")
    written = live_real_writes(real_roots, since_ns)
    if written:
        leaks.append("the editors wrote to the real user data during shutdown: " + ", ".join(written[:5]))
    return leaks


def live_case(cfg: rah_build.Config, tmp: Path, flavor: str, notes=None) -> list[str]:
    problems: list[str] = []
    person = client = job = reader = None
    timers: list = []
    output: list[str] = []
    stopped = False
    bridge_data = None
    discovery = None
    phase = "live"
    started = time.time_ns()
    client_closed = shutdown_checked = False
    # The real user-data roots of both editors (roaming and local): nothing of either flavor may be written there, while the
    # bridge runs and again after the person's editor and the sandbox have both exited.
    real_roots = [Path(value) / "Redot" for value in (os.environ.get("APPDATA"), os.environ.get("LOCALAPPDATA")) if value
                  and not inside(Path(value), tmp)]

    def rpc(endpoint, body=None):
        code, data = handoff_http(bridge_data, endpoint, body)
        handoff_require(code == 200 and not data.get("error"), "person control request failed: %s%s" % (
            endpoint, " (" + str(data.get("error"))[:120] + ")" if isinstance(data, dict) and data.get("error") else ""))
        return data

    def stop_person():
        nonlocal stopped
        if person is not None and not stopped:
            handoff_require(person.poll() is None, "person editor exited unexpectedly")
            code, acknowledged = handoff_request_quit(bridge_data, person)
            stopped = True
            reader.join(timeout=10)
            handoff_finish_person(output, 0, code, flavor, acknowledged, notes, "live")

    try:
        project = fresh_fixture(tmp, "live-" + flavor, "read_surface")
        if flavor == "rah":
            live_prepare(project)
        shutil.copytree(REPO / "bridge/addons/rah_bridge", project / "addons/rah_bridge")
        plugin = project / "addons/rah_bridge/plugin.gd"
        source = plugin.read_text(encoding="utf-8")
        quit_line = "\t\t\tget_tree().quit.call_deferred()"
        handoff_require(source.count(quit_line) == 1, "bridge quit hook differs")
        # The acknowledgement boundary shares the diagnostics stream, as in the handoff gate.
        plugin.write_text(source.replace(quit_line, '\t\t\tprint("RAH gate quit acknowledged")\n' + quit_line), encoding="utf-8")
        with (project / "project.godot").open("a", encoding="utf-8") as stream:
            stream.write('\n[editor_plugins]\nenabled=PackedStringArray("res://addons/rah_bridge/plugin.cfg")\n')
        env = isolated_env(tmp / ("live-" + flavor + "-person"))
        env["RAH_BRIDGE_TEST"] = "1"
        exe = cfg.work / flavor / CONSOLE_EXE
        code, version = run_bounded([str(exe), "--headless", "--audio-driver", "Dummy", "--quit-after", "2", "--version"], project, env, 30)
        handoff_require(code == 0 and version.strip(), "person engine version check failed")
        job = ProcessJob()
        timers.append(handoff_watchdog(job, 1800))
        person = job.start([str(exe), "--headless", "--editor", "--path", str(project), "--audio-driver", "Dummy",
                            "--quit-after", "10000000"], cwd=project, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

        def read_output(proc):
            for line in proc.stdout:
                output.append(line.decode("utf-8", "replace"))

        reader = threading.Thread(target=read_output, args=(person,), daemon=True)
        reader.start()
        discovery = handoff_bridge_file(project, env)
        bridge_data = handoff_wait_bridge(discovery, person)
        handoff_wait_ready(bridge_data, person)
        client = start_client(cfg, project, tmp / ("live-" + flavor + "-sandbox"), "gate-live-" + flavor, env_overlay=env)
        timers.append(handoff_watchdog(client.job, 1800))
        initialize(client)
        listing = client.request("tools/list", timeout=60)
        tools = listing.get("result", {}).get("tools", [])
        names = {item["name"] for item in tools}
        handoff_require({"live_status", "live_call", "host_info", "handoff_apply"} <= names, "required live tools missing")
        carrying = {item["name"] for item in tools if "live" in item.get("_meta", {}).get("rah/contexts", [])}
        handoff_require(carrying == LIVE_DESCRIPTOR_TOOLS, "the live context is declared by the wrong tools")
        by_name = {item["name"]: item for item in tools}
        status_tool, call_tool = by_name["live_status"], by_name["live_call"]
        handoff_require(status_tool["annotations"].get("readOnlyHint") is True and status_tool["annotations"].get("openWorldHint") is True
                        and status_tool["_meta"]["rah/requires"] == ["network"], "live_status descriptor differs")
        handoff_require(call_tool["annotations"].get("readOnlyHint") is False and call_tool["annotations"].get("destructiveHint") is True
                        and call_tool["annotations"].get("openWorldHint") is True
                        and call_tool["_meta"]["rah/requires"] == ["network", "external_side_effects"], "live_call descriptor differs")

        def call(name, args=None, expected_error=None):
            reply = client.request("tools/call", {"name": name, "arguments": args or {}}, timeout=180)
            result = reply.get("result", {})
            handoff_require(not protocol_has_path(reply, name == "host_info"), "sandbox reply leaks a path")
            if expected_error:
                details = protocol_error_details(result)
                handoff_require("error" not in reply and result.get("isError") is True and details.get("code") == expected_error,
                                "sandbox refusal code differs: " + name)
                return details
            failed = protocol_error_details(result) if result.get("isError") else {}
            handoff_require("error" not in reply and not result.get("isError"), "sandbox tool call failed: %s%s" % (
                name, " (%s %s: %s)" % (failed.get("code"), failed.get("reason"), str((result.get("content") or [{}])[0].get("text", "")).splitlines()[0][:120]) if failed else ""))
            data = result.get("structuredContent")
            handoff_require(isinstance(data, dict), "sandbox result missing")
            return data

        info = call("host_info")
        workspace = Path(info.get("project", {}).get("path", ""))
        handoff_require(info.get("ready") is True and workspace.is_dir() and inside(workspace, tmp / ("live-" + flavor + "-sandbox")),
                        "sandbox workspace unavailable")
        hooks = HandoffTestHooks(rpc)

        def bridge(endpoint, body=None, **kw):
            return handoff_http(bridge_data, endpoint, body, **kw)

        def raw(endpoint, body=None, token=None, origin=False):
            return handoff_http_raw(bridge_data, endpoint, body or {}, token=token, origin=origin)

        def during_apply(probe):
            hooks.delay_apply(4000, "respond")
            request = client.send("tools/call", {"name": "handoff_apply", "arguments": {}})
            time.sleep(1.5)
            probed = probe()
            reply = client.wait_for(lambda m: m.get("id") == request, 120)
            handoff_require(reply is not None and not reply.get("result", {}).get("isError"), "the delayed handoff failed")
            return reply["result"]["structuredContent"].get("status"), probed

        def isolation():
            handoff_require(discovery.is_file() and inside(discovery, tmp), "the bridge file is not in the isolated user data")
            for root in real_roots:
                handoff_require(not (root / "rah" / discovery.name).exists(), "the bridge file leaked to the real user data")
            written = live_real_writes(real_roots, started)
            handoff_require(not written, "the editors wrote to the real user data: " + ", ".join(written[:5]))
            paths = call("host_info").get("paths", {})
            handoff_require(paths and all(inside(value, tmp) for value in paths.values()), "sandbox user data is not isolated")

        def after_exit():
            nonlocal client_closed, shutdown_checked
            # The person's editor has quit; the sandbox exits with its client. Only then is the real user data looked at again.
            if client is not None and not client_closed:
                client_closed = True
                handoff_require(client.close(timeout=15) == 0, "launcher shutdown failed")
            shutdown_checked = True
            leaks = live_shutdown_leaks(real_roots, started, discovery.name)
            handoff_require(not leaks, "; ".join(leaks))

        harness = LiveHarness(
            project, workspace, call, bridge, raw, lambda: rpc("hello"), hooks, token=bridge_data["token"],
            header_auth=lambda endpoint: handoff_header_auth(bridge_data, endpoint),
            oversized=lambda endpoint: live_oversized(bridge_data, endpoint),
            fake_bridge=lambda kind, action: live_fake_bridge(project, discovery, kind, action),
            during_apply=during_apply, stop_person=stop_person, isolation=isolation, extras=flavor == "rah", after_exit=after_exit)
        phase = "live scenario"
        (live_rah_scenario if flavor == "rah" else live_stock_scenario)(harness)
    except HandoffFailure as error:
        problems.append(str(error))
    except PermissionError:
        problems.append("live files locked")
    except Exception as error:  # noqa: BLE001
        frame = traceback.extract_tb(error.__traceback__)[-1]
        problems.append(phase + " operation failed: " + type(error).__name__ + " at " + Path(frame.filename).name + ":" + str(frame.lineno))
    finally:
        for timer, expired in timers:
            timer.cancel()
            timer.join(timeout=15)
            if expired.is_set():
                problems.append("live wall-clock timeout")
        if client is not None and not client_closed:
            client_closed = True
            try:
                if client.close(timeout=15) != 0:
                    problems.append("launcher shutdown failed")
            except Exception:  # noqa: BLE001
                problems.append("launcher cleanup failed")
        if job is not None:
            try:
                if person is not None and not stopped and person.poll() is not None:
                    problems.append("person editor exited unexpectedly")
                elif person is not None and not stopped and bridge_data is not None:
                    stop_person()
            except Exception:  # noqa: BLE001
                problems.append("person normal shutdown failed")
            try:
                job.close()
                if person is not None and not stopped:
                    person.wait(timeout=10)
            except Exception:  # noqa: BLE001
                problems.append("person editor cleanup failed")
        if reader is not None:
            reader.join(timeout=10)
        if person is not None:
            person.stdout.close()
        if not shutdown_checked and discovery is not None:
            # A case that ended early still has both editors gone by now: look at the real user data once more.
            problems.extend(live_shutdown_leaks(real_roots, started, discovery.name))
        (tmp / ("live-" + flavor + "-person.log")).write_text("".join(output), encoding="utf-8")
        if problem_lines("".join(output)):
            problems.append("person editor logged unexplained errors or warnings")
    return problems


def gate_live(cfg: rah_build.Config, tmp: Path) -> None:
    if not (REPO / "bridge/addons/rah_bridge/plugin.cfg").is_file():
        record("live", False, "bridge add-on missing")
        return
    if not all((cfg.work / folder / name).is_file() for folder, name in
               (("stock", CONSOLE_EXE), ("rah", CONSOLE_EXE), ("rah", EDITOR_EXE), ("rah", "rah.exe"))):
        record("live", False, "required live binary missing")
        return
    problems: list[str] = []
    for flavor in ("rah", "stock"):
        notes: list[str] = []
        found = live_case(cfg, tmp, flavor, notes)
        if found == ["live files locked"]:
            print(f"[NOTE] live-{flavor}: files locked, retrying once", flush=True)
            time.sleep(5)
            found = live_case(cfg, tmp / "retry", flavor, notes)
        # An unknown stock crash alone may retry the whole case on a fresh copy.
        for attempt in range(2):
            if (flavor != "stock" or not found or not notes or notes[-1] != "unknown"
                    or any(not p.startswith("person editor crash unknown:") for p in found)):
                break
            notes.clear()
            found = live_case(cfg, tmp / ("unknown-retry-" + str(attempt)), flavor, notes)
        problems.extend(flavor + ": " + p for p in found)
    record("live", not problems, "; ".join(problems) if problems else
           "live edits, one undo step each, never saved or loaded from disk, built-in resources, animation keys and tile cells, refusals, "
           "the person's redo and Inspector merges protected, native idle checks, the whole version contract, the outcome ring, undo ladder, "
           "handoff beside live, both editors isolated from both real user-data roots, and stock Redot's unsupported passed "
           "(RAH exits 0; stock may only show its known post-quit E21 crash after the quit acknowledgement)")
