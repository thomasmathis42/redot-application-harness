"""Global save point of external TileSet atlas commands, checked against the file and the live TileSet."""

from __future__ import annotations

from pathlib import Path
import hashlib
import re

import rah_build

from .addons import addons_call, addons_require
from .common import fresh_fixture, initialize, start_client


SCENE, GROUND, HALF, FONT = "res://tiles.tscn", "res://ground.tres", "res://half.tres", "res://font.tres"
NAME = "tileset_atlas_set_property"
# Every atlas write, each on source 0 as the one before left it. Their undo targets differ.
WRITES = (
    (NAME, {"source": 0, "property": "name", "value": "Checked"}),
    ("tileset_tiles_create", {"source": 0, "tiles": [{"atlas_coords": [1, 1]}]}),
    ("tileset_tiles_auto", {"source": 0, "mode": "create_opaque"}),
    ("tileset_alternative_create", {"source": 0, "atlas_coords": [0, 0]}),
    ("tileset_tiles_remove", {"source": 0, "tiles": [{"atlas_coords": [1, 0]}]}),
    ("tileset_atlas_add", {"texture": "res://extra.png"}),
)


def check_atlas_readiness(cfg: rah_build.Config, tmp: Path) -> None:
    """The project is ready exactly when no atlas edit, undo or redo is missing from its file."""
    source = fresh_fixture(tmp, "atlas-readiness", "tiles")
    (source / "font.tres").write_text(
        '[gd_resource type="LabelSettings" format=3]\n\n[resource]\nfont_size = 20\n', encoding="utf-8")
    client = start_client(cfg, source, tmp / "atlas-readiness-data", "atlas-readiness",
                          env_overlay={"RAH_TEST_TOOLS": "1"}, test_tools=True)
    serial = 0

    def call(tool, **args):
        return addons_call(client, tool, args)

    def look(path):
        """The saved and the live state: a font size, or source 0's name and tiles with the source count."""
        text = (root / path[6:]).read_text(encoding="utf-8")
        if path == FONT:
            live = next(p["value"] for p in call("property_list", resource=path, limit=1000)["properties"]
                        if p["name"] == "font_size")
            return int(re.search(r"^font_size = (\d+)$", text, re.M)[1]), live
        # Tile order (E40) and the next alternative id (E38) are known undo differences, so neither is compared.
        block_id = re.search(r'^sources/0 = SubResource\("([^"]+)"\)$', text, re.M)[1]
        block = text.split(f'id="{block_id}"]\n', 1)[1].split("\n[", 1)[0]
        name = re.search(r'^resource_name = "([^"]*)"$', block, re.M)
        disk = (name[1] if name else "",
                {tuple(map(int, t)) for t in re.findall(r"^(\d+):(\d+)/(\d+) = ", block, re.M)},
                len(re.findall(r"^sources/\d+ = ", text, re.M)))
        info = call("tileset_info", path=path, source=0)
        return disk, (next(s["name"] for s in info["sources"] if s["id"] == 0),
                      {(*t["atlas_coords"], a) for t in info["tiles"] for a in t["alternatives"]},
                      len(info["sources"]))

    def state(path, disk, live, label):
        addons_require(look(path) == (disk, live), f"atlas {label}: {path[6:]} state differs")

    def ready(expected, label):
        """Checks the global history, host_info and the snapshot. Returns the global history."""
        history = call("editor_history", scene=SCENE)["global"]
        addons_require(history["unsaved"] is not expected, f"atlas {label}: global history differs")
        addons_require(call("host_info")["upgrade_ready"] is expected, f"atlas {label}: readiness differs")
        if expected:
            files = call("project_snapshot")["files"]
            addons_require(all(files[p[6:]] == hashlib.sha256((root / p[6:]).read_bytes()).hexdigest()
                               for p in (GROUND, HALF, FONT)), f"atlas {label}: snapshot differs")
        else:
            addons_call(client, "project_snapshot", error="busy")
        return history

    def edit(path=GROUND, save=True):
        """One new value: an atlas name, or the font size through the Inspector. Returns before, after, result."""
        nonlocal serial
        serial += 1
        before = look(path)[1]
        if path == FONT:
            result = call("resource_set_property", path=path, property="font_size", value=20 + serial, save=save)
        else:
            result = call(NAME, path=path, source=0, property="name", value=f"Edit {serial}", save=save)
        after = look(path)[1]
        addons_require(after != before, f"atlas edit {serial}: {path[6:]} did not change")
        return before, after, result

    def step(tool, path=GROUND, save=True):
        return call(tool, scene=SCENE, resource=path, save=save)

    def clean(label):
        """A scene save writes every pending external edit."""
        call("scene_save", path=SCENE)
        for path in (GROUND, HALF, FONT):
            disk, live = look(path)
            addons_require(disk == live, f"atlas {label}: scene save left {path[6:]} pending")
        ready(True, label + ", scene saved")

    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        call("scene_open", path=SCENE)
        clean("start")

        # 1. Each saved write, its saved undo and its saved redo are ready, one global action apart.
        for tool, args in WRITES:
            before = look(GROUND)[1]
            position = call("editor_history", scene=SCENE)["global"]["position"]
            result = call(tool, path=GROUND, save=True, **args)
            after = look(GROUND)[1]
            addons_require(after != before and result["history"] == "global", f"atlas {tool}: edit differs")
            for label, value, offset in (("edit", after, 1), ("undo", before, 0), ("redo", after, 1)):
                if label != "edit":
                    step("editor_" + label)
                state(GROUND, value, value, f"{tool} saved {label}")
                history = ready(True, f"{tool} saved {label}")
                addons_require(history["position"] == position + offset and
                               history["actions"][position + 1] == result["action"],
                               f"atlas {tool} saved {label}: history position differs")

        # 2. Unsaved steps are ready only at the save point, which a saved redo moves.
        old, new, _ = edit(save=False)
        state(GROUND, old, new, "unsaved edit")
        ready(False, "unsaved edit")
        step("editor_undo", save=False)
        state(GROUND, old, old, "undo to save point")
        ready(True, "undo to save point")
        step("editor_redo")
        state(GROUND, new, new, "first save by redo")
        ready(True, "first save by redo")
        step("editor_undo", save=False)
        state(GROUND, new, old, "unsaved undo")
        ready(False, "unsaved undo")
        step("editor_redo", save=False)
        state(GROUND, new, new, "return to saved redo")
        ready(True, "return to saved redo")

        # 3. Saving one file never certifies another, whichever save path wrote it.
        for pending, saved in ((GROUND, FONT), (FONT, GROUND)):
            label = f"{saved[6:]} saved over pending {pending[6:]}"
            old, new, _ = edit(pending, save=False)
            _, other, _ = edit(saved)
            state(pending, old, new, label)
            state(saved, other, other, label)
            ready(False, label)
            clean(label)
            state(pending, new, new, label)

        # An unsaved undo survives a saved commit that reuses its version.
        old, new, _ = edit()
        step("editor_undo", save=False)
        edit(HALF)
        state(GROUND, new, old, "undo behind another atlas")
        ready(False, "undo behind another atlas")
        clean("undo behind another atlas")
        state(GROUND, old, old, "undo behind another atlas")

        # The named file selects the shared stack: this undoes HALF and saves GROUND.
        edit()
        old, new, _ = edit(HALF)
        step("editor_undo", GROUND)
        state(HALF, new, old, "undo saved through another atlas")
        ready(False, "undo saved through another atlas")
        clean("undo saved through another atlas")

        # 4. Restored bytes make the old actions stale, on the undo stack and on the redo stack.
        for undo_first in (False, True):
            label = "revert of a saved " + ("undo" if undo_first else "edit")
            old, new, result = edit()
            if undo_first:
                result = step("editor_undo")
            ready(True, "before " + label)
            call("transaction_revert", id=result["transaction"]["id"])
            value = new if undo_first else old
            state(GROUND, value, value, label)
            addons_require(not ready(True, label)["actions"], f"atlas {label}: stale global actions")

        # A revert can leave the atlas source outside the resource cache. Select a different
        # TileSet and flush its edits so the dock cannot mark the first file for us.
        old, new, saved = edit()
        edit(HALF)
        step("editor_undo", HALF)
        clean("before undo of a reloaded source")
        for tool, disk, live in (("editor_undo", new, old), ("editor_redo", old, new)):
            label = tool + " of a reloaded source"
            step(tool, HALF, save=False)  # The action owns GROUND even though HALF selects the stack.
            if tool == "editor_undo":
                addons_call(client, "transaction_revert", {"id": saved["transaction"]["id"]}, error="unsaved")
            state(GROUND, disk, live, label)
            ready(False, label)
            clean(label)
            state(GROUND, live, live, label)

        # Discard replaces the source, but the font keeps the shared history
        # dirty. Neither direction may step an action on the detached object.
        for tool in ("editor_undo", "editor_redo"):
            original, _, saved = edit()
            old_font, new_font, _ = edit(FONT, save=False)
            edit(save=False)
            if tool == "editor_redo":
                step("editor_undo", save=False)
            call("transaction_revert", id=saved["transaction"]["id"], discard=True)
            history = ready(False, tool)
            transactions = call("transaction_list")
            for selector, save in ((GROUND, True), (HALF, False)):
                addons_call(client, tool, {"scene": SCENE, "resource": selector, "save": save}, error="conflict")
                addons_require(ready(False, tool) == history and call("transaction_list") == transactions,
                               tool + " advanced detached history")
                state(GROUND, original, original, tool)
                state(FONT, old_font, new_font, tool)
            clean(tool)
            state(FONT, new_font, new_font, tool)

        # A rejected save must keep an earlier edit in the same TileSet.
        old, pending, _ = edit(save=False)
        position = ready(False, "before rejection")["position"]
        call("rah_test_inject", point="after_handler")
        addons_call(client, NAME, {"path": GROUND, "source": 0, "property": "name", "value": "Rejected"},
                    error="invariant_failed")
        state(GROUND, old, pending, "rejected save")
        addons_require(ready(False, "rejected save")["position"] == position, "rejected atlas edit moved history")
        clean("retry")
        state(GROUND, pending, pending, "retry")
    finally:
        code = client.close()
    addons_require(code == 0, "atlas readiness client shutdown failed")
