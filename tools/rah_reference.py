#!/usr/bin/env python3
"""Generate the differential goldens with the reference editor (design, section 14).

For every case in tests/differential/cases.json this tool makes a fresh copy of the
fixture project, pins the editor and project settings, runs the reference editor
(<work>/reference, built by `rah_build.py reference`) headless with a step file that
drives the stock UI handlers, collects the files saved after the operation, after undo
and after redo, dumps their structure with the **stock** editor and
tools/rah_scene_dump.gd, and writes the raw outputs to tests/differential/golden/<case>/.

Golden layout:
  golden/index.json                 reference series hash, per-case status and labels
  golden/<case>/result.json         driver result, exit code, filtered log, file lists
  golden/<case>/<label>/<res path with '/' replaced by '__'>   files that differ from the
                                    fixture after that save (label: op, undo, redo)
  golden/<case>/<label>/dump.json   stock structural dump of those files

Goldens hold only res:// paths: the output is scanned for machine paths before it is
written. The `differential` gate (tools/rah_gates.py) compares RAH's saves with these
files; it never runs the reference editor itself.

Usage:
  python tools/rah_reference.py [--config FILE] [--reference DIR] [--stock DIR]
                                [--jobs N] [--keep] [case ...]
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import re
import shutil
import sys
import tempfile
import threading
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "tools"))

import rah_build  # noqa: E402

CASES = REPO / "tests" / "differential" / "cases.json"
GOLDEN = REPO / "tests" / "differential" / "golden"
DUMPER = REPO / "tools" / "rah_scene_dump.gd"
CONSOLE_EXE = rah_build.CONSOLE_EXE
# Editor settings file name for the pinned release ("redot-26.3-stable" -> 26.3).
SETTINGS_FILE = "editor_settings-" + ".".join(rah_build.REDOT_TAG.split("-")[1].split(".")[:2]) + ".tres"

# The driver quits itself; --quit-after is the backstop. It counts frames, and a headless
# editor runs frames fast, so it must cover the first import of the fixture.
QUIT_AFTER = 20000
RUN_TIMEOUT = 600
DUMP_TIMEOUT = 120
LABELS = ("op", "undo", "redo")
RESOURCE_SUFFIXES = (".tscn", ".tres", ".scn", ".res", ".escn")
FILE_OPERATIONS = ("file_move", "file_rename", "file_duplicate", "file_delete")
ANIMATION_OPERATIONS = ("animation_key_insert", "animation_key_delete", "animation_key_move")
# Sprite art and sprite sheets (M6c step 5b): the tools of the same names.
ART_OPERATIONS = ("sprite_art_create_sibling", "sprite_art_convert", "sprite_frames_add_from_sheet",
                  "sprite_frames_animation_add", "sprite_frames_animation_set")
ART_STEPS = ("sprite_art_open", "sprite_art_confirm", "sprite_frames_pick", "sprite_frames_add",
             "sprite_frames_animation_add", "sprite_frames_animation_rename", "sprite_frames_animation_set")
# TileSet atlas commands and TileMapLayer brushes (M6c step 5c): the tools of the same names.
TILE_SET_OPERATIONS = ("tileset_atlas_add", "tileset_atlas_set_property", "tileset_tiles_auto", "tileset_tiles_create",
                       "tileset_tiles_remove", "tileset_alternative_create")
TILE_MAP_OPERATIONS = ("tilemap_paint", "tilemap_paint_terrain")
TILE_OPERATIONS = TILE_SET_OPERATIONS + TILE_MAP_OPERATIONS
TILE_STEPS = ("tileset_open", "tileset_source_pick", "tilemap_open", "tilemap_brush", "tilemap_terrain",
              "tilemap_stroke") + TILE_SET_OPERATIONS
SCENE_OP_STEPS = ("add_node", "instance", "rename", "reparent", "delete", "duplicate", "change_type", "save_branch",
                  "attach_script", "detach_script", "set_property", "resource_set_property", "resource_create",
                  "import_set_options", "animation_edit") + FILE_OPERATIONS + ANIMATION_OPERATIONS + ART_STEPS + TILE_STEPS

ABSOLUTE_PATH = re.compile(r"(?<![a-z0-9_])[a-z]:[\\/]|\\\\[^\\\s/]+[\\/]|(?<![a-z0-9_:])/(?:home|users)/", re.IGNORECASE)
LOG_LINE = re.compile(r"^(ERROR|WARNING|SCRIPT ERROR|USER ERROR|USER WARNING)\b|^\s+at:|RAH reference", re.IGNORECASE)

print_lock = threading.Lock()


def log(msg: str) -> None:
    with print_lock:
        print(f"[rah_reference] {msg}", flush=True)


# --- Cases and the step translator -------------------------------------------------------


def load_cases() -> dict:
    data = json.loads(CASES.read_text(encoding="utf-8"))
    if data.get("schema_version") != 1:
        raise SystemExit("unsupported cases.json schema")
    return data


def art_steps(op: str, args: dict) -> list[dict]:
    """The reference steps of a sprite art or sprite sheet case (M6c step 5b).

    The Sprite2D editor's preview dialog is opened (settings typed into its spin boxes: the dialog's own defaults
    where the case gives none) and confirmed on a later frame. The SpriteFrames panel picks the animation in its
    list first, as a person must (which records Change Animation where the node plays another one: M6C-D22), then
    runs the Select Frames dialog or the animation control; a named add is Add Animation then a rename."""
    node = args["node"]
    if op in ("sprite_art_create_sibling", "sprite_art_convert"):
        return [{"op": "sprite_art_open", "node": node, "kind": args["kind"],
                 "simplification": args.get("simplification", 2), "shrink": args.get("shrink", 0),
                 "grow": args.get("grow", 2)},
                {"op": "sprite_art_confirm"}]
    if op == "sprite_frames_add_from_sheet":
        base = {"node": node, "animation": args["animation"], "sheet": args["sheet"], "h": args["h"], "v": args["v"]}
        for key in ("frame_size", "separation", "offset", "cells"):
            if key in args:
                base[key] = list(args[key])
        return [{"op": "sprite_frames_pick", "mode": "add", **base},
                {"op": "sprite_frames_add", **base, "order": args.get("order", "selection")}]
    if op == "sprite_frames_animation_add":
        return [{"op": "sprite_frames_animation_add", "node": node, "name": args["name"]},
                {"op": "sprite_frames_animation_rename", "name": args["name"]}]
    if op == "sprite_frames_animation_set":
        setting = {key: args[key] for key in ("fps", "loop") if key in args}
        return [{"op": "sprite_frames_pick", "mode": "set", "node": node, "animation": args["animation"], **setting},
                {"op": "sprite_frames_animation_set", "animation": args["animation"], **setting}]
    raise ValueError(f"unknown art operation {op!r}")


def tile_history(case: dict) -> str:
    """The undo history a tile case's operation records in: "global" or "scene" (M6C-D28, M6C-D30).

    A .tres TileSet records its atlas commands in the global history; a TileSet built into a scene in that scene's.
    The inspector's atlas fields record in the global history even for a built-in TileSet (the inspector edits a
    proxy object). Brushes always record in the scene's."""
    args = case["arguments"]
    if case["operation"] in TILE_MAP_OPERATIONS:
        return "scene"
    if case["operation"] == "tileset_atlas_set_property" or str(args["path"]).endswith((".tres", ".res")):
        return "global"
    return "scene"


def tile_history_rah(case: dict) -> str:
    """The undo history RAH's tool records a tile case's operation in (M6C-D30).

    The same as the reference's (`tile_history`), except an atlas inspector field of a TileSet built into a scene: the
    editor's inspector records it in the global history (it edits a proxy object), RAH records it in the scene's like
    every other atlas command, so the scene's own save and unsaved marker follow it."""
    if case["operation"] == "tileset_atlas_set_property" and not str(case["arguments"]["path"]).endswith((".tres", ".res")):
        return "scene"
    return tile_history(case)


def tile_steps(op: str, args: dict) -> list[dict]:
    """The reference steps of a TileSet or TileMapLayer case (M6c step 5c).

    The TileSet is opened in the TileSet editor and the source clicked in its list (the editor shows one source at
    a time), then the command runs. A brush case selects the layer, opens the panel on the tab the brush needs,
    sets the brush on the panel's controls and drags on the viewport (M6C-D31)."""
    if op in TILE_SET_OPERATIONS:
        steps = [{"op": "tileset_open", "path": args["path"], **({"sub_resource": args["sub_resource"]} if "sub_resource" in args else {})}]
        if "source" in args:
            steps.append({"op": "tileset_source_pick", "source": args["source"]})
        step = {"op": op}
        for key, value in args.items():
            if key not in ("path", "sub_resource", "save", "source"):
                step[key] = value
        if "source" in args:
            step["source"] = args["source"]
        steps.append(step)
        return steps
    node = args["node"]
    stroke = {"op": "tilemap_stroke", "tool": args["tool"], "points": [list(p) for p in args["points"]]}
    for key in ("seed",):
        if key in args:
            stroke[key] = args[key]
    if op == "tilemap_paint":
        pattern = "pattern" in args
        steps = [{"op": "tilemap_open", "node": node, "tab": "patterns" if pattern else "tiles"}]
        brush: dict = {"op": "tilemap_brush"}
        for key in ("tiles", "pattern", "transform", "random", "scattering", "contiguous"):
            if key in args:
                brush[key] = args[key]
        steps.append(brush)
        if args.get("erase"):
            stroke["erase"] = True
        steps.append(stroke)
        return steps
    steps = [{"op": "tilemap_open", "node": node, "tab": "terrains"}]
    picked = {"op": "tilemap_terrain", "terrain_set": args["terrain_set"], "terrain": args.get("terrain", 0),
              "mode": args.get("mode", "connect"), "contiguous": args.get("contiguous", True)}
    if "tile" in args:
        picked["tile"] = args["tile"]
    if args.get("erase"):
        picked["erase"] = True
        stroke["erase"] = True
    steps.append(picked)
    stroke["terrain"] = True
    steps.append(stroke)
    return steps


def reference_steps(data: dict, case: dict) -> dict:
    """Translate one case into the reference driver's step file.

    One declaration (cases.json) feeds both sides: the RAH call sequence in the gate and
    this step list. The reference does what the UI does: select, then act, then save; a
    named add is create-then-rename (two stock undo steps)."""
    settings = dict(data.get("editor_settings", {}))
    settings.update(case.get("editor_settings", {}))
    args = case["arguments"]
    op = case["operation"]
    steps: list[dict] = [{"op": "settings", "editor_settings": settings}]
    if case["scene"]:
        steps.append({"op": "open"})
    if op in FILE_OPERATIONS:
        # File operations are the FileSystem dock's commands. The dock records no editor undo,
        # so there is no undo or redo label; transaction revert is the undo.
        step = {"op": op}
        for key in ("path", "name", "paths", "to", "force", "overwrite", "create_folder"):
            if key in args:
                step[key] = list(args[key]) if isinstance(args[key], list) else args[key]
        return {"schema_version": 1, "case": case["id"], "scene": case["scene"],
                "steps": steps + [step, {"op": "snapshot", "label": "op"}],
                "project_settings": {**data.get("project_settings", {}), **case.get("project_settings", {})}}
    if case.get("tier0"):
        steps.append({"op": op, "arguments": args})
    elif op in ANIMATION_OPERATIONS:
        # The Animation panel: select the player (it shows the animation), then act on keys. A key insert
        # selects the keyed nodes first, as the Inspector's key icon acts on the selection.
        base = {"player": args["player"], "animation": args["animation"]}
        steps.append({"op": "animation_edit", **base})
        step = {"op": op, **base}
        if op == "animation_key_insert":
            steps.append({"op": "select", "nodes": list(args["nodes"])})
            step.update({"nodes": list(args["nodes"]), "property": args["property"], "time": args["time"],
                         "overwrite": bool(args.get("overwrite", False))})
            for key in ("reset", "bezier"):
                if key in args:
                    step[key] = bool(args[key])
        else:
            step["keys"] = [{"track": int(k["track"]), "time": k["time"]} for k in args["keys"]]
            if op == "animation_key_move":
                step.update({"offset": args["offset"], "overwrite": bool(args.get("overwrite", False))})
        steps.append(step)
    elif op in ART_OPERATIONS:
        # The Sprite2D or SpriteFrames editor acts on the selected node.
        steps.append({"op": "select", "nodes": [args["node"]]})
        steps.extend(art_steps(op, args))
    elif op in TILE_OPERATIONS:
        # A brush acts on the selected layer; a TileSet is opened in its own editor.
        if op in TILE_MAP_OPERATIONS:
            steps.append({"op": "select", "nodes": [args["node"]]})
        steps.extend(tile_steps(op, args))
    elif op == "add":
        steps.append({"op": "select", "nodes": [args["parent"]]})
        steps.append({"op": "add_node", "parent": args["parent"], "type": args["type"]})
        if args.get("name"):
            steps.append({"op": "select", "nodes": ["$created"]})
            steps.append({"op": "rename", "node": "$created", "name": args["name"]})
    elif op == "instance":
        steps.append({"op": "select", "nodes": [args["parent"]]})
        steps.append({"op": "instance", "parent": args["parent"], "paths": list(args["paths"]),
                      "index": args.get("index", -1)})
    elif op == "rename":
        steps.append({"op": "select", "nodes": [args["node"]]})
        steps.append({"op": "rename", "node": args["node"], "name": args["name"]})
    elif op == "reparent":
        steps.append({"op": "select", "nodes": list(args["nodes"])})
        steps.append({"op": "reparent", "nodes": list(args["nodes"]), "new_parent": args["new_parent"],
                      "index": args.get("index", -1),
                      "keep_global_transform": bool(args.get("keep_global_transform", True))})
    elif op == "delete":
        steps.append({"op": "select", "nodes": list(args["nodes"])})
        steps.append({"op": "delete", "nodes": list(args["nodes"]),
                      "delete_animation_tracks": bool(args.get("delete_animation_tracks", True))})
    elif op in ("duplicate", "detach_script"):
        steps.append({"op": "select", "nodes": list(args["nodes"])})
        steps.append({"op": op, "nodes": list(args["nodes"])})
    elif op == "change_type":
        steps.append({"op": "select", "nodes": list(args["nodes"])})
        steps.append({"op": op, "nodes": list(args["nodes"]), "type": args["type"]})
    elif op == "save_branch":
        steps.append({"op": "select", "nodes": [args["node"]]})
        steps.append({"op": op, "node": args["node"], "path": args["path"],
                      "overwrite": bool(args.get("overwrite", False)),
                      "reset_position": bool(args.get("reset_position", True)),
                      "reset_rotation": bool(args.get("reset_rotation", False)),
                      "reset_scale": bool(args.get("reset_scale", False))})
    elif op == "attach_script":
        steps.append({"op": "select", "nodes": list(args["nodes"])})
        step = {"op": op, "nodes": list(args["nodes"])}
        for key in ("script", "new_script", "inherits", "template"):
            if args.get(key):
                step[key] = args[key]
        steps.append(step)
    else:
        raise ValueError(f"unknown operation {op!r} in case {case['id']}")
    steps.append({"op": "save", "label": "op"})
    if case.get("undo_redo"):
        count = int(case.get("reference_undo_steps", 1))
        steps.append({"op": "undo", "count": count})
        steps.append({"op": "save", "label": "undo"})
        steps.append({"op": "redo", "count": count})
        steps.append({"op": "save", "label": "redo"})
    extra = {}
    if case.get("tier0"):
        resource_history = op == "resource_set_property" and args["path"].endswith((".tres", ".res"))
        extra = {"save_scene": op == "set_property" or (op == "resource_set_property" and not resource_history),
                 "resource_history": resource_history}
    if op in TILE_OPERATIONS:
        # A .tres TileSet and the inspector's atlas fields record in the global history (the file is saved, not the
        # scene); a field edit of a built-in TileSet saves the scene, whose own history is not the one that changed.
        history = tile_history(case)
        scene_file = op in TILE_MAP_OPERATIONS or not str(args["path"]).endswith((".tres", ".res"))
        extra = {"save_scene": scene_file, "resource_history": history == "global"}
        if history == "global" and scene_file:
            extra["global_history_stays_unsaved"] = True
    return {**extra, "schema_version": 1, "case": case["id"], "scene": case["scene"], "steps": steps,
            "project_settings": {**data.get("project_settings", {}), **case.get("project_settings", {})}}


def step_plan_hash(data: dict, case: dict) -> str:
    return hashlib.sha256(json.dumps(reference_steps(data, case), sort_keys=True,
                                     separators=(",", ":")).encode("utf-8")).hexdigest()


# --- Project and user-data preparation ---------------------------------------------------


def tres_value(value) -> str:
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, (int, float)):
        return repr(value)
    return '"' + str(value).replace("\\", "\\\\").replace('"', '\\"') + '"'


def pin_editor_settings(user_root: Path, settings: dict) -> None:
    """Write the pinned editor settings into the isolated user data, as the launcher does
    for sandboxes, so the first scan and every handler already see them."""
    folder = user_root / "appdata" / "redot"
    folder.mkdir(parents=True, exist_ok=True)
    lines = ['[gd_resource type="EditorSettings" format=3]', "", "[resource]"]
    for key in sorted(settings):
        lines.append(f"{key} = {tres_value(settings[key])}")
    (folder / SETTINGS_FILE).write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")


def apply_project_settings(project: Path, settings: dict) -> None:
    """Set keys of the form section/name in the copied project.godot."""
    if not settings:
        return
    path = project / "project.godot"
    text = path.read_text(encoding="utf-8")
    for key, value in settings.items():
        section, _, name = key.partition("/")
        line = f"{name}={tres_value(value)}"
        pattern = re.compile(rf"^(\[{re.escape(section)}\]\n(?:[^\[].*\n)*?){re.escape(name)}=.*$", re.M)
        text, n = pattern.subn(lambda m: m.group(1) + line, text, count=1)
        if n == 0:
            header = re.compile(rf"^\[{re.escape(section)}\]\n", re.M)
            if header.search(text):
                text = header.sub(lambda m: m.group(0) + line + "\n", text, count=1)
            else:
                text = text.rstrip("\n") + f"\n\n[{section}]\n\n{line}\n"
    path.write_text(text, encoding="utf-8", newline="\n")


def prepare_project(data: dict, case: dict, project: Path) -> None:
    """Prepare identical project and plugin bytes for the reference and RAH runners."""
    apply_project_settings(project, {**data.get("project_settings", {}), **case.get("project_settings", {})})
    editor = {**data.get("editor_settings", {}), **case.get("editor_settings", {})}
    # The launcher rewrites its settings file at startup. Apply the pinned settings
    # through the enabled plugin on both sides, before either editor becomes ready.
    plugin = project / "addons/rah_ct/plugin.gd"
    lines = "".join("\tget_editor_interface().get_editor_settings().set_setting("
                    + json.dumps(key) + ", " + tres_value(value) + ")\n"
                    for key, value in sorted(editor.items()))
    text = plugin.read_text(encoding="utf-8")
    if text.count("func _enter_tree() -> void:\n") != 1:
        raise RuntimeError("settings hook unavailable")
    plugin.write_text(text.replace("func _enter_tree() -> void:\n",
                                  "func _enter_tree() -> void:\n" + lines), encoding="utf-8", newline="\n")


def fixture_root(data: dict, case: dict | None = None) -> Path:
    """The fixture project of a case (file operations use their own), else the shared one."""
    return REPO / ((case or {}).get("fixture") or data["fixture"])


UID_DIGITS = "abcdefghijklmnopqrstuvwxy012345678"  # The editor's UID alphabet: 'z' is left out, '0' follows 'y'.


def overlay_uid(project_path: str) -> str:
    """A UID derived from a project-relative path, so overlaid scripts get the same sidecar every time."""
    number = int.from_bytes(hashlib.sha256(project_path.encode("utf-8")).digest()[:8], "big") & 0x7FFFFFFFFFFFFFFF
    digits = ""
    while True:
        number, digit = divmod(number, len(UID_DIGITS))
        digits += UID_DIGITS[digit]
        if not number:
            return "uid://" + digits[::-1]


def apply_overlay(project: Path, overlay: dict) -> None:
    """Copy repository folders into the case's project (`overlay`: repository folder -> project folder).

    The bridge add-on is overlaid this way for the protection cases: the real files, not a copy kept in a
    fixture. A script without a `.uid` gets a deterministic one, as a project under version control has it,
    so a golden never lists a sidecar the import would otherwise invent with a random UID."""
    for source, target in sorted(overlay.items()):
        if target.startswith("/") or ".." in target.split("/"):
            raise ValueError("overlay targets are project-relative folders")
        shutil.copytree(REPO / source, project / target)
        for script in sorted((project / target).rglob("*.gd")):
            sidecar = script.with_name(script.name + ".uid")
            if not sidecar.exists():
                relative = script.relative_to(project).as_posix()
                sidecar.write_text(overlay_uid(relative) + chr(10), encoding="utf-8", newline=chr(10))


def fresh_project(data: dict, dest: Path, case: dict | None = None) -> Path:
    if dest.exists():
        shutil.rmtree(dest)
    root = fixture_root(data, case)
    shutil.copytree(root, dest,
                    ignore=lambda folder, names: [".godot"] if Path(folder) == root and ".godot" in names else [])
    if (case or {}).get("overlay"):
        apply_overlay(dest, case["overlay"])
    return dest


def isolated_env(root: Path) -> dict:
    env = dict(os.environ)
    for name, sub in (("APPDATA", "appdata"), ("LOCALAPPDATA", "localappdata"), ("TEMP", "temp"), ("TMP", "temp")):
        d = root / sub
        d.mkdir(parents=True, exist_ok=True)
        env[name] = str(d)
    for k in ("RAH_PORT", "RAH_TOKEN", "RAH_SESSION", "RAH_REFERENCE_STEPS", "RAH_REFERENCE_RESULT", "RAH_REFERENCE_OUT"):
        env.pop(k, None)
    return env


def run_bounded(cmd: list[str], cwd: Path, env: dict, timeout: int) -> tuple[int, str]:
    # The gates' contained, bounded runner (a Windows job object kills descendants). Imported
    # lazily so rah_gates can import this module for the differential gate.
    import rah_gates  # noqa: PLC0415
    return rah_gates.run_bounded(cmd, cwd, env, timeout)


# --- File comparison and the stock dumper ------------------------------------------------


def project_files(root: Path) -> dict[str, bytes]:
    """Every project file, including sidecars/hidden files; only root .godot is excluded."""
    files = {}
    for f in root.rglob("*"):
        if not f.is_file():
            continue
        rel = f.relative_to(root)
        if rel.parts[0] == ".godot":
            continue
        files["res://" + rel.as_posix()] = f.read_bytes()
    return files


def changed_files(saved: dict[str, bytes], original: dict[str, bytes]) -> tuple[dict[str, bytes], list[str]]:
    changed = {p: b for p, b in saved.items() if original.get(p) != b}
    deleted = sorted(p for p in original if p not in saved)
    return changed, deleted


def golden_name(res_path: str) -> str:
    return res_path[len("res://"):].replace("/", "__")


def dump_structures(stock_dir: Path, data: dict, imported_godot: Path | None, files: dict[str, bytes],
                    work: Path, env: dict, case: dict | None = None, deleted=()) -> tuple[dict | None, str]:
    """Run the stock dumper on a fixture copy overlaid with the saved files.

    Returns (dump wrapper or None, problem text)."""
    targets = sorted(p for p in files if p.endswith(RESOURCE_SUFFIXES))
    if not targets:
        return {"schema_version": 1, "files": {}}, ""
    project = fresh_project(data, work / "dump-project", case)
    for res_path in deleted:
        # A moved or deleted file must not stay behind, or its old path would still load.
        (project / res_path[len("res://"):]).unlink(missing_ok=True)
    for res_path, blob in files.items():
        target = project / res_path[len("res://"):]
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(blob)
    if imported_godot and imported_godot.is_dir():
        # The reference run already imported this copy; reuse its UID cache so the stock
        # loader resolves uid:// references without a second import pass.
        shutil.copytree(imported_godot, project / ".godot", ignore=shutil.ignore_patterns("editor"))
    helper = project / ".rah_dump"
    helper.mkdir()
    shutil.copy2(DUMPER, helper / "rah_scene_dump.gd")
    (helper / ".gdignore").write_bytes(b"")
    cmd = [str(stock_dir / CONSOLE_EXE), "--headless", "--path", str(project), "--audio-driver", "Dummy",
           "--quit-after", "2", "--script", "res://.rah_dump/rah_scene_dump.gd", "--",
           "--output", "res://.rah_dump/dump.json", *targets]
    code, out = run_bounded(cmd, project, env, DUMP_TIMEOUT)
    problems = [ln for ln in out.splitlines() if LOG_LINE.match(ln)]
    dump_path = helper / "dump.json"
    if code != 0:
        return None, f"stock dumper exit code {code}: " + "; ".join(problems[:3])
    if not dump_path.is_file():
        return None, "stock dumper wrote no dump.json: " + "; ".join(problems[:3])
    if problems:
        return None, "stock dumper log is not clean: " + "; ".join(problems[:3])
    try:
        return json.loads(dump_path.read_text(encoding="utf-8")), ""
    except ValueError as e:
        return None, f"stock dump is not valid JSON: {e}"


# --- Path scanning -----------------------------------------------------------------------


def machine_needles() -> list[str]:
    """Strings that identify this machine: the repository's folder names, the user folders
    and names. None of them may appear in a golden file."""
    needles = set()
    for p in (REPO, Path.home()):
        for part in p.parts[1:]:
            if len(part) >= 3:
                needles.add(part)
    for name in ("USERNAME", "COMPUTERNAME", "USERPROFILE", "USERDOMAIN"):
        v = os.environ.get(name, "")
        if len(v) >= 3:
            needles.add(v)
    # Words that are product names or generic folder names, not identifiers: the repository's
    # own folder name, the engine's name and the Windows profile root.
    generic = {REPO.name.lower(), "users", "home"}
    generic.update(w.lower() for w in re.split(r"[^a-z0-9]+", rah_build.REDOT_REMOTE + " " + rah_build.REDOT_TAG, flags=re.I) if w)
    return sorted((n for n in needles if n.lower() not in generic), key=len, reverse=True)


def path_problems(text: str, needles: list[str]) -> list[str]:
    problems = []
    if ABSOLUTE_PATH.search(text):
        problems.append("absolute path")
    lowered = text.lower()
    for n in needles:
        if n.lower() in lowered:
            problems.append("machine identifier")
            break
    return problems


def json_strings(value) -> list[str]:
    """Every string inside a JSON value, unescaped (a JSON-escaped source-relative path
    such as editor\\\\docks would otherwise look like a UNC path)."""
    if isinstance(value, str):
        return [value]
    if isinstance(value, dict):
        return [s for k, v in value.items() for s in json_strings(k) + json_strings(v)]
    if isinstance(value, list):
        return [s for v in value for s in json_strings(v)]
    return []


def sanitize_log(out: str, needles: list[str]) -> list[str]:
    """Keep the error, warning and driver lines of an engine log, with any machine path or
    identifier replaced by a placeholder."""
    lines = []
    for ln in out.splitlines():
        if not LOG_LINE.match(ln):
            continue
        ln = re.sub(r"[a-z]:[\\/][^\s\"<>|]*", "<absolute path>", ln, flags=re.IGNORECASE)
        for n in needles:
            ln = re.sub(re.escape(n), "<machine>", ln, flags=re.IGNORECASE)
        lines.append(ln)
    return lines


def diagnostic_lines(out: str) -> list[str]:
    """Comparable severity lines; keep ordering and duplicates, remove paths/addresses."""
    lines = []
    for line in out.splitlines():
        if not re.match(r"^(ERROR|WARNING|SCRIPT ERROR|USER ERROR|USER WARNING)\b", line, re.I):
            continue
        line = re.sub(r"(?:res|user)://[^\s\"<>|]+|[a-z]:[\\/][^\s\"<>|]+|\\\\[^\s\"<>|]+|(?<![\w:])/(?:[^\s\"<>|]+)",
                      "<path>", line, flags=re.I)
        line = re.sub(r"\b0x[0-9a-f]+\b|(?<=@)[0-9]+\b", "<address>", line, flags=re.I)
        for needle in machine_needles():
            line = re.sub(re.escape(needle), "<machine>", line, flags=re.I)
        lines.append(line)
    return lines


# --- One case ----------------------------------------------------------------------------


class CaseOutcome:
    def __init__(self, case_id: str):
        self.case_id = case_id
        self.status = "failed"  # ok | refused | noop | failed
        self.detail = ""
        self.labels: list[str] = []
        self.problems: list[str] = []
        self.result: dict = {}
        self.files: dict[str, dict[str, bytes]] = {}
        self.deleted: dict[str, list[str]] = {}
        self.dumps: dict[str, dict] = {}


def run_case(data: dict, case: dict, reference_dir: Path, stock_dir: Path, tmp: Path, needles: list[str]) -> CaseOutcome:
    outcome = CaseOutcome(case["id"])
    work = tmp / case["id"]
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    project = fresh_project(data, work / "project", case)
    prepare_project(data, case, project)
    original = project_files(project)

    plan = reference_steps(data, case)
    steps_file = work / "steps.json"
    steps_file.write_text(json.dumps(plan, indent=2), encoding="utf-8")
    result_file = work / "result.json"
    out_dir = work / "out"
    user_root = work / "user"
    env = isolated_env(user_root)
    pin_editor_settings(user_root, plan["steps"][0]["editor_settings"])
    env["RAH_REFERENCE_STEPS"] = str(steps_file)
    env["RAH_REFERENCE_RESULT"] = str(result_file)
    env["RAH_REFERENCE_OUT"] = str(out_dir)

    cmd = [str(reference_dir / CONSOLE_EXE), "--headless", "--editor", "--path", str(project),
           "--audio-driver", "Dummy", "--quit-after", str(QUIT_AFTER)]
    code, out = run_bounded(cmd, project, env, RUN_TIMEOUT)
    (work / "reference.log").write_text(out, encoding="utf-8", errors="replace")

    result: dict = {}
    if result_file.is_file():
        try:
            result = json.loads(result_file.read_text(encoding="utf-8"))
        except ValueError:
            outcome.problems.append("the driver's result file is not valid JSON")
    else:
        outcome.problems.append(f"the driver wrote no result file (exit code {code})")
    if code == -999:
        outcome.problems.append("the reference run hit the wall-clock timeout")
    elif code != 0:
        outcome.problems.append(f"the reference editor exited with code {code}")
    if result and not result.get("ok", False):
        outcome.problems.append("the driver reported a failed step")

    op_steps = [s for s in result.get("steps", []) if s.get("op") in SCENE_OP_STEPS]
    statuses = [s.get("status") for s in op_steps]
    if "refused" in statuses:
        outcome.status = "refused"
    elif statuses and all(s == "done" for s in statuses):
        outcome.status = "ok"
    elif statuses and "noop" in statuses and "error" not in statuses:
        outcome.status = "noop"
    outcome.detail = "; ".join(f"{s.get('op')}: {s.get('status')}" + (f" ({s['message']})" if s.get("message") else "")
                               for s in result.get("steps", []) if s.get("op") not in ("settings", "select"))

    # Expected outcome from the case declaration.
    if case["expected"] == "ok":
        if outcome.status not in ("ok", "noop"):
            outcome.problems.append(f"expected ok, reference reported {outcome.status}")
        elif outcome.status == "noop" and (case.get("undo_redo", False) or case["operation"] in FILE_OPERATIONS):
            outcome.problems.append("expected a change, reference reported a no-op")
    elif outcome.status != "refused":
        outcome.problems.append(f"expected {case['expected']}, reference reported {outcome.status}")

    for label in LABELS:
        saved_dir = out_dir / label
        if not saved_dir.is_dir():
            continue
        saved = project_files(saved_dir)
        changed, deleted = changed_files(saved, original)
        file_case = case["operation"] in FILE_OPERATIONS
        if deleted and not file_case:
            outcome.problems.append(f"{label}: files missing after save: " + ", ".join(deleted))
        outcome.labels.append(label)
        outcome.files[label] = changed
        outcome.deleted[label] = deleted if file_case else []
        dump, problem = dump_structures(stock_dir, data, project / ".godot", changed, work / label, env, case, deleted if file_case else ())
        if dump is None:
            outcome.problems.append(f"{label}: {problem}")
        else:
            outcome.dumps[label] = dump

    outcome.result = {
        "schema_version": 1,
        "case": case["id"],
        "scene": case["scene"],
        "operation": case["operation"],
        "expected": case["expected"],
        "step_plan_sha256": step_plan_hash(data, case),
        "status": outcome.status,
        "exit_code": code,
        "driver": result,
        "labels": {label: ({"files": sorted(outcome.files.get(label, {})), "deleted": outcome.deleted.get(label, [])}
                           if case["operation"] in FILE_OPERATIONS else {"files": sorted(outcome.files.get(label, {}))})
                   for label in outcome.labels},
        "log": diagnostic_lines(out),
        "problems": outcome.problems,
    }
    if outcome.problems:
        outcome.status = "failed" if outcome.status == "failed" or case["expected"] == "ok" and outcome.status not in ("ok", "noop") else outcome.status
    return outcome


def write_golden(outcome: CaseOutcome, golden_root: Path, needles: list[str]) -> list[str]:
    """Write one case's golden folder after scanning every byte for machine paths."""
    problems = []
    staged: dict[Path, bytes] = {}
    texts: dict[Path, str] = {}  # What is scanned: raw files as text, JSON documents by their strings.
    folder = golden_root / outcome.case_id
    staged[folder / "result.json"] = (json.dumps(outcome.result, indent=2, sort_keys=True) + "\n").encode("utf-8")
    texts[folder / "result.json"] = "\n".join(json_strings(outcome.result))
    for label in outcome.labels:
        for res_path, blob in outcome.files.get(label, {}).items():
            staged[folder / label / golden_name(res_path)] = blob
            texts[folder / label / golden_name(res_path)] = blob.decode("utf-8", errors="replace")
        if label in outcome.dumps:
            staged[folder / label / "dump.json"] = (json.dumps(outcome.dumps[label], indent=1, sort_keys=True) + "\n").encode("utf-8")
            texts[folder / label / "dump.json"] = "\n".join(json_strings(outcome.dumps[label]))
    for path, text in texts.items():
        for p in path_problems(text, needles):
            problems.append(f"{path.relative_to(golden_root).as_posix()}: {p}")
        for encoding in ("utf-16-le", "utf-16-be"):
            for problem in path_problems(staged[path].decode(encoding, errors="ignore"), needles):
                problems.append(f"{path.relative_to(golden_root).as_posix()}: {problem} ({encoding})")
    if problems:
        return problems
    if folder.exists():
        shutil.rmtree(folder)
    for path, blob in staged.items():
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(blob)
    return []


# --- Driver ------------------------------------------------------------------------------


def check_reference_build(reference_dir: Path, allow_stale: bool) -> str:
    marker = reference_dir / "build.json"
    if not marker.is_file() or not (reference_dir / CONSOLE_EXE).is_file():
        raise SystemExit("no reference build; run: python tools/rah_build.py reference")
    info = json.loads(marker.read_text(encoding="utf-8"))
    series = rah_build.reference_series_hash()
    if info.get("reference_series") != series and not allow_stale:
        raise SystemExit("the reference build does not match engine/reference (rebuild it, or pass --allow-stale)")
    if info.get("commit") != rah_build.REDOT_COMMIT:
        raise SystemExit("the reference build is not at the pinned Redot commit")
    return series


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--config", default=str(REPO / "tools" / "build.local.ini"))
    ap.add_argument("--reference", help="reference build folder (default <work>/reference)")
    ap.add_argument("--stock", help="stock build folder (default <work>/stock)")
    ap.add_argument("--golden", default=str(GOLDEN), help="golden root to write")
    ap.add_argument("--jobs", type=int, default=4, help="cases run in parallel")
    ap.add_argument("--keep", action="store_true", help="keep the temporary folder")
    ap.add_argument("--allow-stale", action="store_true", help="run even if the reference build is older than engine/reference")
    ap.add_argument("cases", nargs="*", help="case ids (default: all)")
    a = ap.parse_args()
    cfg = rah_build.Config(Path(a.config))
    reference_dir = Path(a.reference) if a.reference else cfg.work / "reference"
    stock_dir = Path(a.stock) if a.stock else cfg.work / "stock"
    if not (stock_dir / CONSOLE_EXE).is_file():
        raise SystemExit("no stock build to run the dumper with; run: python tools/rah_build.py stock")
    series = check_reference_build(reference_dir, a.allow_stale)

    data = load_cases()
    cases = data["cases"]
    if a.cases:
        wanted = set(a.cases)
        unknown = wanted - {c["id"] for c in cases}
        if unknown:
            raise SystemExit("unknown case id(s): " + ", ".join(sorted(unknown)))
        cases = [c for c in cases if c["id"] in wanted]
    golden_root = Path(a.golden)
    golden_root.mkdir(parents=True, exist_ok=True)
    needles = machine_needles()
    tmp = Path(tempfile.mkdtemp(prefix="rah-reference-", dir=cfg.work))
    log(f"{len(cases)} case(s), {a.jobs} at a time; reference series {series}")

    outcomes: dict[str, CaseOutcome] = {}
    try:
        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, a.jobs)) as pool:
            futures = {pool.submit(run_case, data, c, reference_dir, stock_dir, tmp, needles): c["id"] for c in cases}
            for fut in concurrent.futures.as_completed(futures):
                cid = futures[fut]
                try:
                    o = fut.result()
                except Exception as e:  # noqa: BLE001
                    o = CaseOutcome(cid)
                    o.problems.append(f"exception: {type(e).__name__}: {e}")
                    o.result = {"schema_version": 1, "case": cid, "status": "failed", "problems": o.problems}
                outcomes[cid] = o
                write_problems = write_golden(o, golden_root, needles)
                o.problems.extend(write_problems)
                flag = "FAIL" if o.problems else "ok"
                log(f"[{flag}] {cid}: {o.status}; {o.detail}" + ("; " + "; ".join(o.problems) if o.problems else ""))
    finally:
        if not a.keep:
            shutil.rmtree(tmp, ignore_errors=True)
        else:
            log("temporary folder kept")

    index_path = golden_root / "index.json"
    index = {"schema_version": 1, "tag": rah_build.REDOT_TAG, "reference_series": series, "cases": {}}
    if index_path.is_file():
        try:
            previous = json.loads(index_path.read_text(encoding="utf-8"))
            if previous.get("reference_series") == series:
                index["cases"] = previous.get("cases", {})
        except ValueError:
            pass
    for cid, o in outcomes.items():
        index["cases"][cid] = {"status": o.status, "labels": o.labels, "problems": o.problems}
    index["cases"] = dict(sorted(index["cases"].items()))
    index_path.write_text(json.dumps(index, indent=2) + "\n", encoding="utf-8", newline="\n")

    failed = [cid for cid, o in outcomes.items() if o.problems]
    log(f"{len(outcomes) - len(failed)} case(s) generated cleanly, {len(failed)} with problems")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
