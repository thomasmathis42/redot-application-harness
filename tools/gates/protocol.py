"""Protocol (M1) gate: read-tool schemas, fixture facts, confinement and embedded docs."""

from __future__ import annotations

from pathlib import Path
import hashlib
import json
import os
import re
import shutil

import rah_build  # noqa: E402

from .common import REPO, canonical, fresh_fixture, initialize, record, start_client

M1_TOOLS = ("project_info", "settings_get", "class_docs", "file_list", "scene_read",
            "resource_read", "script_validate", "config_warnings", "log_read", "log_mark",
            "guide", "known_issues")

M1_ARGUMENTS = {
    "project_info": (),
    "settings_get": ("keys", "prefix", "changed_only", "limit", "offset"),
    "class_docs": ("class", "search", "members", "include_inherited", "limit"),
    "file_list": ("dir", "recursive", "pattern", "type", "limit", "offset"),
    "scene_read": ("path", "node", "max_depth", "properties"),
    "resource_read": ("path", "subresources", "max_depth"),
    "script_validate": ("path", "paths", "dir", "source", "functions"),
    "config_warnings": ("path", "node"),
    "log_read": ("since", "errors_only", "limit"),
    "log_mark": ("label",),
    "guide": ("section",),
    "known_issues": ("id", "search"),
}

PROTOCOL_PATH = re.compile(r"(?<![a-z0-9_])[a-z]:[\\/]|\\\\[^\\\s/]+[\\/][^\\\s/]+|(?<!:)//[^/\s]+/[^/\s]+", re.IGNORECASE)


def protocol_has_path(value, host_info: bool = False) -> bool:
    """Inspect decoded strings, including the duplicate JSON in MCP text content."""
    if isinstance(value, dict):
        for key, item in value.items():
            # Both fields are existing host_info isolation evidence, not tool data.
            if host_info and key == "paths":
                continue
            if host_info and key == "project" and isinstance(item, dict):
                item = {k: v for k, v in item.items() if k != "path"}
            if protocol_has_path(key) or protocol_has_path(item, host_info):
                return True
    elif isinstance(value, list):
        return any(protocol_has_path(item, host_info) for item in value)
    elif isinstance(value, str):
        try:
            decoded = json.loads(value)
        except (ValueError, TypeError):
            pass
        else:
            if isinstance(decoded, (dict, list)):
                return protocol_has_path(decoded, host_info)
        return bool(PROTOCOL_PATH.search(value))
    return False


def protocol_error_details(result: dict) -> dict:
    for data in (result.get("structuredContent", {}), result):
        if isinstance(data, dict) and isinstance(data.get("details"), dict):
            return data["details"]
    # The MCP adapter renders make_error details as JSON in the text block.
    for block in result.get("content", []):
        text = block.get("text", "")
        if "\ndetails: " in text:
            try:
                data, _ = json.JSONDecoder().raw_decode(text.split("\ndetails: ", 1)[1])
                if isinstance(data, dict):
                    return data
            except ValueError:
                pass
    return {}


def protocol_error_code(result: dict):
    return protocol_error_details(result).get("code")


def protocol_schema_problems(name: str, schema: dict) -> list[str]:
    problems = []
    properties = schema.get("properties", {})
    required = {"path"} if name in ("scene_read", "resource_read", "config_warnings") else set()
    if set(properties) != set(M1_ARGUMENTS[name]):
        problems.append(name + " argument names differ")
    if set(schema.get("required", [])) != required:
        problems.append(name + " required arguments differ")
    for key in set(M1_ARGUMENTS[name]) - required:
        if not isinstance(properties.get(key), dict) or "default" not in properties[key]:
            problems.append(name + " optional argument lacks default")
            break
    return problems


def protocol_snapshot(folder: Path) -> dict[str, str]:
    """Hash every project file, including sidecars; only the root cache is excluded."""
    if not folder.is_dir():
        raise RuntimeError("protocol snapshot unavailable")
    result = {}

    def inaccessible(error):
        raise RuntimeError("protocol snapshot unreadable") from None

    for root, dirs, files in os.walk(folder, onerror=inaccessible, followlinks=False):
        if Path(root) == folder:
            dirs[:] = [name for name in dirs if name != ".godot"]
        for name in files:
            path = Path(root) / name
            with path.open("rb") as stream:
                result[path.relative_to(folder).as_posix()] = hashlib.file_digest(stream, "sha256").hexdigest()
    return result


def protocol_dependency_problems(cfg: rah_build.Config, tmp: Path) -> list[str]:
    """Prepare hostile dependencies before launch, leaving the clean session untouched."""
    project = fresh_fixture(tmp, "protocol-bad-project", "read_surface")
    bad = project / "bad"
    bad.mkdir()
    outside = tmp / "outside.png"
    shutil.copyfile(project / "art/dot.png", outside)
    (tmp / "outside.gd").write_text("extends Resource\n", encoding="utf-8")
    for name, dependency in (("outside", outside.as_posix()), ("traversal", "res://../x.png")):
        (bad / (name + ".tscn")).write_text(
            '[gd_scene load_steps=2 format=3]\n\n'
            '[ext_resource type="Texture2D" path=' + json.dumps(dependency) + ' id="1"]\n\n'
            '[node name="Bad" type="Sprite2D"]\ntexture = ExtResource("1")\n', encoding="utf-8")
    problems = []
    c = None
    try:
        c = start_client(cfg, project, tmp / "protocol-bad-data", "gate-protocol-bad")
        initialize(c)
        # host_info waits for readiness; no hostile resource is read before this.
        ready = c.request("tools/call", {"name": "host_info", "arguments": {}}, timeout=900)
        if ready.get("result", {}).get("structuredContent", {}).get("ready") is not True:
            raise RuntimeError("dependency sandbox not ready")
        probes = [(tool, {"path": "res://bad/" + kind + ".tscn"}, kind + " dependency")
                  for kind in ("outside", "traversal")
                  for tool in ("scene_read", "resource_read", "config_warnings")]
        probes.append(("script_validate", {"path": "res://main.gd",
                       "source": 'extends Node2D\nconst BAD = preload("../../outside.gd")\n'}, "source preload"))
        for tool, path in (("script_validate", "res://main.gd"), ("script_write", "res://brush.gd")):
            probes.append((tool, {"path": path, "source": 'uses Ink, "user://stroke.gd"\n'}, "trait list"))
            probes.append((tool, {"path": path, "source": 'extends Node\nfunc request() -> Error:'
                                  '\n    return ResourceLoader.load_threaded_request("user://palette.tres")\n'},
                           "threaded request"))
            probes.append((tool, {"path": path, "source": 'extends Node\nfunc message() -> String:'
                                  '\n    return "%s" % ResourceLoader.load_threaded_request("user://ink.tres")\n'},
                           "formatted threaded request"))
        for tool, arguments, label in probes:
            reply = c.request("tools/call", {"name": tool, "arguments": arguments})
            if protocol_has_path(reply):
                problems.append(tool + " " + label + " leaks path")
            result = reply.get("result", {})
            if "error" in reply or result.get("isError") is not True or protocol_error_code(result) != "bad_path":
                problems.append(tool + " " + label + " did not return bad_path")
    except Exception:  # noqa: BLE001
        problems.append("inconclusive: dependency probes failed")
    finally:
        if c is not None:
            try:
                if c.close() != 0:
                    problems.append("dependency launcher shutdown failed")
            except Exception:
                problems.append("dependency shutdown cleanup failed")
    return problems


def gate_protocol(cfg: rah_build.Config, tmp: Path) -> None:
    project = fresh_fixture(tmp, "protocol-project", "read_surface")
    problems = []
    c = None
    tools = {}
    snapshots = []
    try:
        c = start_client(cfg, project, tmp / "protocol-data", "gate-protocol",
                         env_overlay={"RAH_TEST_TOOLS": "1"})
        initialize(c)
        listing = c.request("tools/list", timeout=900)
        if protocol_has_path(listing):
            problems.append("tools/list contains an absolute path")
        tools = {t["name"]: t for t in listing.get("result", {}).get("tools", [])}

        if any(name.startswith("rah_test_") for name in tools):
            problems.append("test tools exposed without launcher flag")

        def check(ok, message):
            if not ok:
                problems.append(message)

        def call(name, arguments=None, error=None, label=None):
            if name not in tools:
                return {}
            reply = c.request("tools/call", {"name": name, "arguments": arguments or {}})
            check(not protocol_has_path(reply, name == "host_info"), name + " contains an absolute path")
            result = reply.get("result", {})
            if error is not None:
                check("error" not in reply and result.get("isError") is True
                      and protocol_error_code(result) == error, (label or name) + " did not return " + error)
                return {}
            check("error" not in reply and result.get("isError") is not True,
                  name + " call failed")
            data = result.get("structuredContent")
            check(isinstance(data, dict), name + " lacks structuredContent")
            return data if isinstance(data, dict) else {}

        info = call("host_info")
        check(info.get("ready") is True, "protocol sandbox not ready")
        workspace = info.get("project", {}).get("path")
        if not isinstance(workspace, str) or not Path(workspace).is_dir() or canonical(workspace) == canonical(project):
            problems.append("protocol workspace copy unavailable")
        else:
            snapshots = [(label, folder, protocol_snapshot(folder))
                         for label, folder in (("workspace", Path(workspace)), ("fixture copy", project))]

        for name in M1_TOOLS:
            if name not in tools:
                problems.append("missing tool " + name)
                continue
            descriptor = tools[name]
            annotations = descriptor.get("annotations", {})
            for key, expected in (("readOnlyHint", True), ("destructiveHint", False),
                                  ("openWorldHint", False), ("idempotentHint", name != "log_mark")):
                check(annotations.get(key) is expected, name + " annotation " + key + " differs")
            # M6C-D43: log_read and log_mark are sandbox logs, and config_warnings, resource_read and script_validate run
            # project code or load files; the person's editor does not run them (live mode).
            check(set(descriptor.get("_meta", {}).get("rah/contexts", [])) == ({"data", "gpu"} if name in ("log_read", "log_mark", "config_warnings", "resource_read", "script_validate") else {"data", "gpu", "live"}),
                  name + " contexts differ")
            schema = descriptor.get("inputSchema", {})
            check(schema.get("type") == "object", name + " input schema is not an object")
            check(schema.get("additionalProperties") is False, name + " input schema is not strict")
            problems.extend(protocol_schema_problems(name, schema))
            arguments = {"settings_get": {"keys": ["application/config/name"]},
                         "class_docs": {"class": "Node"}, "scene_read": {"path": "res://main.tscn"},
                         "resource_read": {"path": "res://data/stats.tres"},
                         "script_validate": {"path": "res://main.gd"},
                         "config_warnings": {"path": "res://main.tscn"}}.get(name, {})
            arguments["rah_unknown_argument"] = True
            reply = c.request("tools/call", {"name": name, "arguments": arguments})
            check(not protocol_has_path(reply), name + " argument error contains an absolute path")
            err = reply.get("error", {})
            check(err.get("code") == -32602 and "rah_unknown_argument" in err.get("message", ""),
                  name + " unknown argument not refused by name")

        if "project_info" in tools:
            data = call("project_info")
            for key, expected in (("name", "RAH Fixture Read Surface"), ("version", "1.2.3"),
                                  ("main_scene", "res://main.tscn")):
                check(data.get(key) == expected, "project_info " + key + " differs")
            check({"name": "GameState", "path": "res://autoload/game_state.gd", "singleton": True}
                  in data.get("autoloads", []), "project_info autoload differs")
            actions = data.get("input_actions", [])
            check("jump" in actions and actions == sorted(actions)
                  and not any(a.startswith("ui_") for a in actions), "project_info input actions differ")

        if "settings_get" in tools:
            data = call("settings_get", {"keys": ["display/window/size/viewport_width",
                                                  "display/window/size/viewport_height", "rah/no_such_setting"]})
            settings = {s["key"]: s for s in data.get("settings", [])}
            for key, expected in (("viewport_width", 640), ("viewport_height", 360)):
                setting = settings.get("display/window/size/" + key, {})
                check(setting.get("value") == expected and setting.get("changed") is True,
                      "settings_get " + key + " differs")
            check(data.get("unknown_keys") == ["rah/no_such_setting"], "settings_get unknown keys differ")
            call("settings_get", {"keys": [], "prefix": "display/"}, "bad_argument")
            call("settings_get", {}, "bad_argument")

        if "class_docs" in tools:
            data = call("class_docs", {"class": "FixtureStats"})
            check(data.get("class") == "FixtureStats" and data.get("script") == "res://scripts/stats.gd"
                  and data.get("base") == "Resource", "class_docs global class differs")
            data = call("class_docs", {"class": "Node"})
            check(data.get("source") in ("doc_data", "classdb") and "Object" in data.get("inherits", [])
                  and data.get("source") == info.get("docs", {}).get("class_docs"), "class_docs build source differs")

        if "file_list" in tools:
            full = call("file_list")
            files = full.get("files", [])
            paths = [f.get("path") for f in files]
            check(paths == sorted(paths) and not any(part.startswith(".") for path in paths
                  for part in path.removeprefix("res://").split("/")), "file_list order or hidden files differ")
            # EditorFileSystem lists resources, not project.godot or generated sidecars.
            expected = {"res://" + f.relative_to(project).as_posix() for f in project.rglob("*")
                        if f.is_file() and f.suffix in (".gd", ".tscn", ".tres", ".png")}
            check(expected.issubset(set(paths)), "file_list fixture files missing")
            dot = next((f for f in files if f.get("path") == "res://art/dot.png"), {})
            check(dot.get("imported") is True and dot.get("import_valid") is True
                  and dot.get("type") == "CompressedTexture2D", "file_list texture import differs")
            total = full.get("total")
            check(total == len(files) and full.get("truncated") is False, "file_list full count differs")
            for offset in (0, 2, len(files), len(files) + 1):
                page = call("file_list", {"limit": 2, "offset": offset})
                check(page.get("files") == files[offset:offset + 2] and page.get("total") == total
                      and page.get("truncated") is (offset + 2 < len(files)), "file_list paging differs")
            maximum = call("file_list", {"limit": 5000})
            check(maximum == full, "file_list maximum limit differs")
            for arguments, label in (({"limit": 0}, "limit zero"), ({"limit": 5001}, "limit overflow"),
                                     ({"offset": -1}, "negative offset")):
                call("file_list", arguments, "bad_argument", "file_list " + label)

        if "scene_read" in tools:
            subtree = call("scene_read", {"path": "res://main.tscn", "node": "Pickup"})
            check([n.get("path") for n in subtree.get("nodes", [])] == ["Pickup", "Pickup/Sprite"],
                  "scene_read subtree differs")
            shallow = call("scene_read", {"path": "res://main.tscn", "max_depth": 0})
            check([n.get("path") for n in shallow.get("nodes", [])] == ["."], "scene_read root depth differs")
            shallow = call("scene_read", {"path": "res://main.tscn", "node": "Pickup", "max_depth": 0})
            check([n.get("path") for n in shallow.get("nodes", [])] == ["Pickup"],
                  "scene_read subtree depth differs")
            data = call("scene_read", {"path": "res://main.tscn"})
            nodes = {n["path"]: n for n in data.get("nodes", [])}
            for path, kind in ((".", "Node2D"), ("Player", "CharacterBody2D"), ("Pickup", "Area2D"),
                               ("Pickup/Sprite", "Sprite2D"), ("Label", "Label")):
                check(nodes.get(path, {}).get("type") == kind, "scene_read main node type differs")
            root = nodes.get(".", {})
            check("level" in root.get("groups", []) and root.get("script") == "res://main.gd",
                  "scene_read root group or script differs")
            player = nodes.get("Player", {})
            check(player.get("instance") == "res://player/player.tscn" and player.get("properties", {}).get("position")
                  == {"type": "Vector2", "text": "Vector2(100, 50)"}, "scene_read player override differs")
            texture = nodes.get("Pickup/Sprite", {}).get("properties", {}).get("texture", {})
            check(texture.get("type") == "Resource" and texture.get("path") == "res://art/dot.png"
                  and texture.get("class") == "CompressedTexture2D", "scene_read texture encoding differs")
            check(nodes.get("Label", {}).get("properties", {}).get("text") == "RAH fixture", "scene_read label differs")
            check(any(all(conn.get(k) == v for k, v in (("signal", "body_entered"), ("from", "Pickup"),
                      ("to", "."), ("method", "_on_pickup_body_entered"))) for conn in data.get("connections", [])),
                  "scene_read connection differs")
            data = call("scene_read", {"path": "res://player/player.tscn"})
            nodes = {n["path"]: n for n in data.get("nodes", [])}
            check(nodes.get(".", {}).get("type") == "CharacterBody2D" and nodes.get(".", {}).get("name") == "Player"
                  and nodes.get("Shape", {}).get("type") == "CollisionShape2D", "scene_read player nodes differ")
            shape = nodes.get("Shape", {}).get("properties", {}).get("shape", {})
            address = "res://player/player.tscn::RectangleShape2D_body"
            check(shape == {"type": "Resource", "class": "RectangleShape2D", "path": address},
                  "scene_read shape address differs")

        if "resource_read" in tools:
            data = call("resource_read", {"path": "res://data/stats.tres"})
            check(data.get("class") == "Resource" and data.get("script_class") == "FixtureStats",
                  "resource_read stats class differs")
            props = data.get("properties", {})
            check(props.get("display_name") == "scout" and props.get("speed") == 200.0
                  and props.get("tags") == {"type": "PackedStringArray", "text": 'PackedStringArray("fast", "small")'},
                  "resource_read stats values differ")
            data = call("resource_read", {"path": "res://player/player.tscn::RectangleShape2D_body"})
            check(data.get("class") == "RectangleShape2D" and data.get("properties", {}).get("size")
                  == {"type": "Vector2", "text": "Vector2(16, 32)"}, "resource_read shape size differs")
            data = call("resource_read", {"path": "res://art/dot.png"})
            check(data.get("class") == "CompressedTexture2D" and (data.get("import") or {}).get("importer") == "texture"
                  and (data.get("import") or {}).get("type") == "CompressedTexture2D", "resource_read texture import differs")

        if "config_warnings" in tools:
            data = call("config_warnings", {"path": "res://main.tscn"})
            check(any(n.get("path") == "Pickup" and n.get("type") == "Area2D" and n.get("warnings")
                      for n in data.get("nodes", [])), "config_warnings missing Pickup warning")
            check(any(n.get("path") == "Checker" and "RAH fixture warning" in n.get("warnings", [])
                      for n in data.get("nodes", [])), "config_warnings missing Checker warning")
            data = call("config_warnings", {"path": "res://player/player.tscn"})
            check(data.get("nodes") == [] and data.get("total") == 0, "config_warnings player is not clean")

        if "script_validate" in tools:
            data = call("script_validate", {"path": "res://scripts/warns.gd"})
            check(any(s.get("valid") is True and any(w.get("name") == "UNUSED_VARIABLE" and w.get("line") == 5
                      for w in s.get("warnings", [])) for s in data.get("scripts", [])), "script_validate warning differs")
            data = call("script_validate", {"path": "res://main.gd", "source": "extends Node2D\nfunc broken(:\n"})
            check(data.get("invalid") == 1 and any(s.get("valid") is False and any(
                  isinstance(e.get("line"), int) and e["line"] > 0 for e in s.get("errors", []))
                  for s in data.get("scripts", [])), "script_validate source error lacks line number")

        # Exercise the shared path helper at each public path-taking entry point.
        for name, field in (("file_list", "dir"), ("scene_read", "path"), ("resource_read", "path"),
                            ("script_validate", "path"), ("config_warnings", "path")):
            if name not in tools:
                continue
            for path in ("res://../main.tscn", "res://.godot/imported/blocked.tscn", "user://blocked.tscn",
                         str(project / "main.tscn"), "main.tscn"):
                call(name, {field: path}, "bad_path")
            missing = "res://rah-missing" if name == "file_list" else "res://rah-missing.gd" if name == "script_validate" else "res://rah-missing.tscn"
            call(name, {field: missing}, "not_found")

        if "log_mark" in tools and "log_read" in tools:
            mark = call("log_mark", {"label": "protocol-gate-mark"})
            seq = mark.get("seq")
            check(isinstance(seq, int), "log_mark sequence missing")
            if isinstance(seq, int):
                data = call("log_read", {"since": seq, "limit": 1})
                lines = data.get("lines", [])
                check(len(lines) == 1 and lines[0].get("seq") == seq
                      and lines[0].get("text") == f"RAH mark {seq}: protocol-gate-mark"
                      and lines[0].get("error") is False, "log_read mark line differs")
                check(data.get("next") == seq + 1, "log_read mark cursor differs")
                check(data.get("dropped") == 0, "log_read mark dropped differs")
                end = call("log_mark", {"label": "protocol-gate-end"}).get("seq")
                check(isinstance(end, int) and end > seq, "log_mark end sequence differs")
                filtered = call("log_read", {"since": seq, "errors_only": True, "limit": 1})
                check(filtered.get("lines") == [], "log_read filtered lines differ")
                check(isinstance(end, int) and filtered.get("next") == end + 1,
                      "log_read filtered scan cursor differs")
                check(filtered.get("dropped") == 0, "log_read filtered dropped differs")
                if isinstance(filtered.get("next"), int):
                    continued = call("log_read", {"since": filtered["next"], "errors_only": True, "limit": 1})
                    check(continued == {"lines": [], "next": filtered["next"], "dropped": 0},
                          "log_read filtered continuation differs")

        # Hash contract for C++: SHA-256 of file bytes with CRLF -> LF, first 16 hex characters.
        for name, relative in (("guide", "skill/guide.md"), ("known_issues", "engine/modules/rah/data/known_issues.json")):
            if name not in tools:
                continue
            raw = (REPO / relative).read_bytes().replace(b"\r\n", b"\n")
            digest = hashlib.sha256(raw).hexdigest()[:16]
            check(info.get("docs", {}).get(name) == digest,
                  "host_info.docs." + name + " differs from repository LF-normalized sha256 prefix")
            data = call(name)
            if name == "guide":
                expected_full = raw.decode("utf-8")
                expected_sections = [ln[3:].strip() for ln in expected_full.splitlines() if ln.startswith("## ")]
                toc = data.get("text", "").replace("\r\n", "\n")
                check(data.get("sections") == expected_sections, "guide default sections differ from repository guide")
                check(0 < len(toc) < len(expected_full), "guide default text should be a compact TOC")
                full = call(name, {"section": "all"})
                text = full.get("text", "").replace("\r\n", "\n")
                check(text == expected_full, "guide(section='all') text differs from repository guide")
                check(hashlib.sha256(text.encode("utf-8")).hexdigest()[:16] == info.get("docs", {}).get(name),
                      "guide tool text hash differs from host_info.docs.guide")
            else:
                expected = json.loads(raw)["issues"]
                check(data.get("issues") == expected and data.get("total") == len(expected),
                      "known_issues tool entries differ from repository JSON")
    except Exception:  # noqa: BLE001
        # Exception messages and server values can contain private filesystem paths.
        problems.append("inconclusive: protocol gate operation failed")
    finally:
        for label, folder, before in snapshots:
            try:
                check(protocol_snapshot(folder) == before, "protocol " + label + " changed")
            except Exception:
                problems.append("protocol " + label + " snapshot failed")
        if c is not None:
            try:
                code = c.close()
                if code != 0:
                    problems.append(f"launcher exit code {code}")
            except Exception:
                problems.append("protocol shutdown cleanup failed")
    if all(name in tools for name in ("scene_read", "resource_read", "config_warnings", "script_validate")):
        problems.extend(protocol_dependency_problems(cfg, tmp))
    record("protocol", not problems, "; ".join(problems) if problems else
           "M1 schemas, fixture facts, errors, limits, snapshots, dependencies, logs and docs match")
