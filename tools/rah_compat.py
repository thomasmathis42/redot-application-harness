"""Optional, offline add-on compatibility specs. Process/MCP policy lives in rah_gates."""

from __future__ import annotations

import json
from pathlib import Path
import re
import shutil
import time

import rah_crashes


ROOT = Path(__file__).resolve().parent.parent / "tests/compat"
LEVELS = ("loads", "data", "tools", "game")
# What the compat session denies (RAH_DENY). external_process is not in it: core game_run needs it to launch its
# instrumented child, and a denied capability refuses every tool that requires it.
DENY = {"network", "person", "external_side_effects", "secrets"}
# What a recording may neither declare nor measure. The launcher's OS-level child-process limit (Windows
# JOB_OBJECT_LIMIT_ACTIVE_PROCESS = 1 in replay sandboxes) applies when external_process is denied for the replay;
# network, person and secrets stay spec discipline (declared capabilities), with no OS firewall.
NO_RECORDING = DENY | {"external_process"}
# Read-only core tools that may verify what an add-on tool changed.
READBACKS = {"resource_read", "scene_read", "property_list", "node_get_property"}
WRITES = {"node_add", "node_set_property", "resource_create", "resource_set_property",
          "import_set_options", "scene_save"}
DATA_TOOLS = WRITES | {"scene_read", "resource_read", "property_list", "node_get_property"}
# Verified adapter recordings (M6d). The step, locator, handler and editor state keys are RAHActionBridge's.
ADAPTER_FORMAT = "rah.compat.adapter"
ADAPTER_MODES = ("golden", "differential")
ADAPTER_KEYS = {"format", "api", "group", "op", "description", "mode", "context", "base", "isolation", "timeout_s",
                "route", "route_policy", "binding", "inputs", "arg_kinds", "method_args", "requires",
                "declared_read_only", "equivalence_ignore", "compare", "editor_state", "roots", "lazy_roots",
                "steps", "dialogs", "samples", "expect"}
STEP_KEYS = {"action", "target", "item", "value", "submit", "index", "text", "column", "frames", "until",
             "timeout_frames", "timeout_s"}
STEP_ACTIONS = {"press", "menu", "set", "select", "wait"}
LOCATOR_KEYS = {"root", "path", "class", "text"}
HANDLER_KEYS = {"class", "title", "text_contains", "owner", "max", "button", "path", "fields"}
EDITOR_STATE_KEYS = {"scenes", "current", "selection", "edit", "main_screen", "files"}
ROOT_KINDS = {"dock", "bottom", "main", "inspector", "container", "tool_menu"}
REQUIREMENTS = {"network", "external_process", "external_side_effects", "person", "gpu", "restart", "secrets"}
ARG_KIND_VALUES = {"res_path", "node_address", "scene_path", "plain"}
COMPARE_MODE_VALUES = {"bytes", "normalized", "exists", "ignore"}
DIALOG_OWNERS = {"addon", "stock_picker"}
OUTCOME_KEYS = {"files", "history", "settings", "log", "dialogs_seen", "undo_check", "idempotent"}
NOT_RECORDABLE = {"network", "person", "secrets", "external_process", "no_editor_ui", "binary_only"}
# Reported by name; any other failure is reported by its own [a-z_] code or as "failed".
ADAPTER_FAILURES = ("unknown_dialog", "native_dialog", "ui_changed", "denied_observed", "denied", "dialog_failed",
                    "window_left_open", "timeout", "not_addon_control", "ambiguous_owner", "method_failed")
ADAPTER_JOB_SECONDS = 900
# Drives, shares and home folders. The classes keep this line itself clear of the patterns a path scan looks for.
LOCAL_PATH = re.compile(r"(?<![a-z0-9_])[a-z]:[\\/]|\\\\[^\\\s/]+[\\/]|(?<!:)//[^/\s]+/[^/\s]+|user[s][\\/]|/hom[e]/",
                        re.IGNORECASE)


class CompatFailure(RuntimeError):
    """Only fixed labels and repository-relative spec identifiers reach reports."""


def require(ok, message):
    if not ok:
        raise CompatFailure(message)


def relative(value):
    return (isinstance(value, str) and bool(value) and not value.startswith(("/", "\\"))
            and "\\" not in value and ":" not in value
            and all(part not in ("", ".", "..") for part in value.split("/")))


def subset(actual, expected):
    """Object expectations are subsets; arrays and scalar types/values are exact."""
    if isinstance(expected, dict):
        return isinstance(actual, dict) and all(k in actual and subset(actual[k], v) for k, v in expected.items())
    if isinstance(expected, list):
        return (isinstance(actual, list) and len(actual) == len(expected)
                and all(subset(a, e) for a, e in zip(actual, expected)))
    return type(actual) is type(expected) and actual == expected


def validate_data_calls(calls):
    """Require a value-specific read after every mutation, before a later mutation."""
    require(all(c["tool"] in DATA_TOOLS and "error" not in c for c in calls),
            "data operations must be successful tier-0 calls")
    for i, write in enumerate(calls):
        tool, args = write["tool"], write.get("arguments", {})
        if tool not in WRITES or tool == "scene_save":
            continue
        reads = []
        for read in calls[i + 1:]:
            if read["tool"] in WRITES:
                break
            reads.append(read)
        def matches_value(expected, value):
            # Resource writes use an address; reads return the encoded resource.
            if isinstance(value, dict) and set(value) == {"resource"}:
                return (isinstance(expected, dict) and expected.get("type") == "Resource"
                        and expected.get("path") == value["resource"])
            return subset(expected, value) and subset(value, expected)
        def property_read(path, node, key, value, resource=False, imported=False):
            for read in reads:
                a, e = read.get("arguments", {}), read.get("expect", {})
                if resource and read["tool"] == "resource_read" and a.get("path") == path:
                    values = e.get("import", {}).get("params", {}) if imported else e.get("properties", {})
                    if key in values and matches_value(values[key], value):
                        return True
                if read["tool"] == "property_list" and not imported and ((resource and a.get("resource") == path and not a.get("sub_resource")) or (not resource and a.get("scene") == path and a.get("node") == node)):
                    for item in e.get("properties", []):
                        if item.get("name") == key and "value" in item and matches_value(item["value"], value):
                            return True
                if not resource and read["tool"] == "node_get_property" and a.get("scene") == path and a.get("node") == node and a.get("property") == key and "value" in e and matches_value(e["value"], value):
                    return True
                if not resource and read["tool"] == "scene_read" and a.get("path") == path:
                    for item in e.get("nodes", []):
                        values = item.get("properties", {})
                        if item.get("path") == node and key in values and matches_value(values[key], value):
                            return True
            return False
        if tool == "node_add":
            parent = args.get("parent", ".")
            node = args.get("name", "") if parent == "." else parent + "/" + args.get("name", "")
            expected_type = write.get("expect", {}).get("type")
            require(bool(expected_type) and any(r["tool"] == "scene_read" and r.get("arguments", {}).get("path") == args.get("scene") and any(n.get("path") == node and n.get("type") == expected_type for n in r.get("expect", {}).get("nodes", [])) for r in reads), "node_add needs expected scene readback")
        elif tool == "node_set_property":
            require("value" in args and property_read(args.get("scene"), args.get("node"), args.get("property"), args["value"]), "node property needs expected readback")
        elif tool == "resource_create":
            require(any(r["tool"] == "resource_read" and r.get("arguments", {}).get("path") == args.get("path") and args.get("class") in (r.get("expect", {}).get("class"), r.get("expect", {}).get("script_class")) for r in reads) and all(property_read(args.get("path"), None, k, v, True) for k, v in args.get("properties", {}).items()), "resource creation needs expected readback")
        elif tool == "resource_set_property":
            require("value" in args and property_read(args.get("path"), None, args.get("property"), args["value"], True), "resource property needs expected readback")
        elif tool == "import_set_options":
            require(isinstance(args.get("options"), dict) and bool(args["options"]) and all(property_read(args.get("path"), None, k, v, True, True) for k, v in args["options"].items()), "import options need expected readback")


def has_local_path(value):
    """True when any key or string names a drive, a share or a home folder."""
    if isinstance(value, dict):
        return any(has_local_path(k) or has_local_path(v) for k, v in value.items())
    if isinstance(value, list):
        return any(has_local_path(v) for v in value)
    return isinstance(value, str) and bool(LOCAL_PATH.search(value))


def golden_subset(actual, expected):
    """subset(), except that an empty object or array expects exactly nothing."""
    if isinstance(expected, dict):
        if not expected:
            return actual == {}
        return isinstance(actual, dict) and all(k in actual and golden_subset(actual[k], v) for k, v in expected.items())
    if isinstance(expected, list):
        return (isinstance(actual, list) and len(actual) == len(expected)
                and all(golden_subset(a, e) for a, e in zip(actual, expected)))
    return type(actual) is type(expected) and actual == expected


def adapter_binding(recording):
    """The bound tool name; manifest:<key> names the add-on's manifest tool <group>_<key>."""
    binding = recording.get("binding", "")
    return recording["group"] + "_" + binding[9:] if binding.startswith("manifest:") else binding


def validate_recording(recording, spec, name):
    """One tests/compat/<id>/adapters/<op>.json: RAH-authored text, never add-on or model bytes."""
    key = re.compile(r"[a-z0-9_]+")
    require(isinstance(recording, dict) and set(recording) <= ADAPTER_KEYS, "unknown adapter recording key: " + name)
    require(recording.get("format") == ADAPTER_FORMAT and type(recording.get("api")) is int and recording["api"] == 1,
            "adapter recording format or api differs: " + name)
    require(recording.get("group") == spec["group"], "adapter recording group differs: " + name)
    op = recording.get("op")
    require(isinstance(op, str) and bool(key.fullmatch(op)) and len(spec["group"] + "_" + op) <= 64
            and name == "adapters/" + op + ".json", "adapter recording op must be its [a-z0-9_] file name: " + name)
    require(isinstance(recording.get("mode"), str) and recording["mode"] in ADAPTER_MODES,
            "adapter recording mode must be golden or differential: " + name)
    require(not has_local_path(recording), "adapter recording contains a local path: " + name)
    require(isinstance(recording.get("description", ""), str), "invalid adapter description: " + name)
    for field, allowed in (("context", {"data", "gpu"}), ("base", {"project", "minimal"}),
                           ("isolation", {"reset", "restart"}), ("route", {"method", "button"}),
                           ("route_policy", {"auto", "button"})):
        require(field not in recording or (isinstance(recording[field], str) and recording[field] in allowed),
                "invalid adapter " + field + ": " + name)
    require("timeout_s" not in recording or (type(recording["timeout_s"]) is int and 1 <= recording["timeout_s"] <= 600),
            "invalid adapter timeout_s: " + name)
    require(type(recording.get("declared_read_only", False)) is bool, "invalid adapter declared_read_only: " + name)
    for field in ("inputs", "arg_kinds", "method_args", "equivalence_ignore", "compare", "editor_state"):
        require(isinstance(recording.get(field, {}), dict), "invalid adapter " + field + ": " + name)
    require(all(isinstance(k, str) and k in recording.get("inputs", {}) and isinstance(v, str) and v in ARG_KIND_VALUES
                for k, v in recording.get("arg_kinds", {}).items()), "invalid adapter arg_kinds: " + name)
    require(all(isinstance(k, str) and bool(k) and isinstance(v, str) and v in COMPARE_MODE_VALUES
                for k, v in recording.get("compare", {}).items()), "invalid adapter compare: " + name)
    require(set(recording.get("editor_state", {})) <= EDITOR_STATE_KEYS, "unknown adapter editor state key: " + name)
    requires = recording.get("requires", [])
    require(isinstance(requires, list) and all(isinstance(r, str) and (r in REQUIREMENTS or r.startswith("dependency:"))
                                               for r in requires), "invalid adapter requires: " + name)
    require(not set(requires) & NO_RECORDING,
            "adapter recording requires a denied capability: " + name)
    roots = recording.get("roots", {})
    require(isinstance(roots, dict) and all(
        isinstance(alias, str) and bool(re.fullmatch(r"\$[a-z0-9_]+", alias)) and isinstance(row, dict)
        and set(row) == {"kind", "class"} and isinstance(row["kind"], str) and row["kind"] in ROOT_KINDS
        and isinstance(row["class"], str) and row["class"]
        for alias, row in roots.items()), "invalid adapter roots: " + name)
    lazy = recording.get("lazy_roots", [])
    require(isinstance(lazy, list) and all(isinstance(r, str) and r and not r.startswith("$") for r in lazy),
            "invalid adapter lazy_roots: " + name)
    steps = recording.get("steps")
    require(isinstance(steps, list) and 1 <= len(steps) <= 64, "adapter recording needs 1 to 64 steps: " + name)
    for step in steps:
        require(isinstance(step, dict) and set(step) <= STEP_KEYS
                and isinstance(step.get("action"), str) and step["action"] in STEP_ACTIONS,
                "adapter steps use action and target: " + name)
        if step["action"] == "wait":
            require("target" not in step, "an adapter wait step takes no target: " + name)
            require("until" not in step or step["until"] == "idle", "an adapter wait step waits for frames or idle: " + name)
            continue
        target = step.get("target")
        require(isinstance(target, dict) and set(target) <= LOCATOR_KEYS
                and all(isinstance(v, str) and v for v in target.values())
                and "root" in target and "class" in target and "@arg:" not in json.dumps(target),
                "an adapter step needs a target locator: " + name)
        require(not target["root"].startswith("$") or target["root"] in roots, "undeclared adapter root alias: " + name)
        require(target["root"] not in lazy or "path" in target, "a lazy adapter root needs an explicit path: " + name)
        require(step["action"] != "set" or "value" in step, "an adapter set step needs a value: " + name)
    dialogs = recording.get("dialogs", [])
    require(isinstance(dialogs, list) and all(isinstance(d, dict) and set(d) <= HANDLER_KEYS
                                              and isinstance(d.get("class"), str) and d["class"] for d in dialogs),
            "invalid adapter dialog handler: " + name)
    for dialog in dialogs:
        owner = dialog.get("owner", "addon")
        require(isinstance(owner, str) and owner in DIALOG_OWNERS, "invalid adapter dialog owner: " + name)
        file_dialog = dialog["class"] in ("FileDialog", "EditorFileDialog")
        require(owner != "stock_picker" or file_dialog,
                "owner stock_picker only answers FileDialog or EditorFileDialog: " + name)
        fields = dialog.get("fields", [])
        require(isinstance(fields, list), "invalid adapter dialog fields: " + name)
        for field in fields:
            require(isinstance(field, dict) and set(field) == {"path", "value"},
                    "invalid adapter dialog field: " + name)
            fpath = field["path"]
            require(isinstance(fpath, str) and bool(fpath) and not fpath.startswith("/")
                    and ".." not in fpath and "\\" not in fpath and ":" not in fpath and "@arg:" not in fpath,
                    "invalid adapter dialog field path: " + name)
            fval = field["value"]
            if file_dialog and isinstance(fval, str) and not re.fullmatch(r"@arg:[a-z0-9_]+", fval):
                valid_val = (bool(fval) and ".." not in fval and not has_local_path(fval)
                             and (fval.startswith(("res://", "user://"))
                                  or not any(ch in fval for ch in ("/", "\\", ":"))))
                require(valid_val, "invalid file dialog field value: " + name)
    samples = recording.get("samples")
    require(isinstance(samples, list) and 1 <= len(samples) <= 16, "adapter recording needs 1 to 16 samples: " + name)
    names = []
    for sample in samples:
        require(isinstance(sample, dict) and set(sample) <= {"name", "args", "fixtures"}
                and isinstance(sample.get("name"), str) and bool(key.fullmatch(sample["name"]))
                and isinstance(sample.get("args", {}), dict) and isinstance(sample.get("fixtures", []), list),
                "invalid adapter sample: " + name)
        # Text only: a recording never carries binary or licensed bytes.
        require(all(isinstance(f, dict) and set(f) == {"path", "text"} and isinstance(f["text"], str)
                    and isinstance(f["path"], str) and f["path"].startswith("res://") and relative(f["path"][6:])
                    for f in sample.get("fixtures", [])), "adapter fixtures are res:// text files: " + name)
        names.append(sample["name"])
    require(len(names) == len(set(names)), "duplicate adapter sample: " + name)
    if recording["mode"] == "golden":
        expect = recording.get("expect")
        require(isinstance(expect, dict) and bool(expect) and set(expect) <= OUTCOME_KEYS,
                "a golden adapter recording needs an outcome expectation: " + name)
        require("binding" not in recording and recording.get("route", "button") == "button",
                "a golden adapter recording has no binding: " + name)
    else:
        require("expect" not in recording or (isinstance(recording["expect"], dict) and bool(recording["expect"])
                                              and set(recording["expect"]) <= OUTCOME_KEYS),
                "invalid adapter outcome expectation: " + name)
        binding = recording.get("binding")
        require(isinstance(binding, str) and bool(binding), "a differential adapter recording needs a binding: " + name)
        calls = [] if "deferred" in spec["tools"] else spec["tools"].get("calls", [])
        covered = {c["tool"] for c in calls if "error" not in c}
        require(adapter_binding(recording) in covered and adapter_binding(recording).startswith(spec["group"] + "_"),
                "a differential adapter recording must bind a tool covered in tools.calls: " + name)


def load_adapters(spec, path):
    """Every spec says which add-on buttons are recorded, or why none can be."""
    block = spec.get("adapters")
    require(isinstance(block, dict), "adapters block missing")
    require(set(block) <= {"recordings", "no_recordings_reason", "not_recordable"}, "unknown adapters key")
    require(("recordings" in block) != ("no_recordings_reason" in block),
            "adapters need exactly one of recordings or no_recordings_reason")
    listed = []
    if "no_recordings_reason" in block:
        require(isinstance(block["no_recordings_reason"], str) and bool(block["no_recordings_reason"].strip()),
                "no_recordings_reason must not be blank")
    else:
        listed = block["recordings"]
        require(isinstance(listed, list) and bool(listed)
                and all(isinstance(p, str) and relative(p) and bool(re.fullmatch(r"adapters/[a-z0-9_]+\.json", p))
                        for p in listed) and len(listed) == len(set(listed)),
                "recordings must list adapters/<op>.json files")
    rows = block.get("not_recordable", [])
    require(isinstance(rows, list) and all(
        isinstance(row, dict) and set(row) == {"control", "reason"} and isinstance(row["control"], str)
        and bool(row["control"].strip()) and row["reason"] in NOT_RECORDABLE for row in rows),
        "invalid not_recordable entry")
    require(not has_local_path(block), "adapters block contains a local path")
    folder = path / "adapters"
    found = sorted(p.relative_to(path).as_posix() for p in folder.rglob("*")) if folder.exists() else []
    require(all(p.endswith(".json") and (path / p).is_file() and not (path / p).is_symlink() for p in found),
            "adapters folder holds a file that is not a JSON recording")
    require(found == sorted(listed), "adapters folder and recordings list differ")
    recordings = []
    for name in listed:
        try:
            recording = json.loads((path / name).read_text(encoding="utf-8"))
        except (OSError, ValueError):
            raise CompatFailure("adapter recording missing or invalid: " + name) from None
        validate_recording(recording, spec, name)
        recordings.append(recording)
    spec["_adapters"] = recordings


def load_spec(identifier, root=ROOT):
    require(bool(re.fullmatch(r"[a-z0-9_]+", identifier)), "invalid compat id")
    path = root / identifier
    try:
        spec = json.loads((path / "spec.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        raise CompatFailure("compat spec missing or invalid") from None
    require(isinstance(spec, dict) and spec.get("id") == identifier, "compat spec id differs")
    require(relative(spec.get("addon")) and "/" not in spec["addon"], "invalid addon folder")
    require(bool(re.fullmatch(r"[a-z0-9_]+", spec.get("group", ""))), "invalid addon group")
    require((path / "project/project.godot").is_file(), "compat project missing")
    require(not (path / "project/addons" / spec["addon"]).exists(), "compat project contains addon payload")
    require(isinstance(spec.get("inputs"), dict) and "addon" in spec["inputs"], "compat inputs missing")
    for name, entry in spec["inputs"].items():
        require(bool(re.fullmatch(r"[a-z0-9_]+", name)) and isinstance(entry, dict), "invalid compat input")
        require(isinstance(entry.get("files"), list) and all(relative(p) for p in entry["files"]), "invalid input file list")
        require(isinstance(entry.get("directories", []), list)
                and all(relative(p) for p in entry.get("directories", [])), "invalid input directory list")
        require(bool(entry["files"] or entry.get("directories")), "empty input declaration")
        require("destination" not in entry or relative(entry["destination"]), "invalid input destination")
    entries = [p for p in spec["inputs"]["addon"]["files"] if p == "plugin.cfg" or p.endswith(".gdextension")]
    require(bool(entries), "addon entry file missing")
    project_config = (path / "project/project.godot").read_text(encoding="utf-8")
    plugins = re.search(r"(?ms)^\[editor_plugins\]\s*(.*?)(?=^\[|\Z)", project_config)
    enabled = plugins and re.search(r"(?m)^enabled\s*=\s*PackedStringArray\(([^\n]*)\)", plugins.group(1))
    plugin_enabled = bool(enabled and '"res://addons/' + spec["addon"] + '/plugin.cfg"' in enabled.group(1) and "plugin.cfg" in entries)
    extension_entries = [p for p in entries if p.endswith(".gdextension")]
    spec["_plugin_enabled"] = plugin_enabled
    require(plugin_enabled or bool(extension_entries), "fixture must enable the declared addon plugin or extension")
    for level in LEVELS:
        entry = spec.get(level)
        require(isinstance(entry, dict), "compat level missing: " + level)
        if "deferred" in entry:
            require(isinstance(entry["deferred"], str) and bool(entry["deferred"].strip())
                    and entry.get("requires") == ["gpu"], "deferral requires a GPU reason")
    require("deferred" not in spec["loads"], "loads cannot be deferred")
    for marker in ("editor_marker", "game_marker"):
        require(isinstance(spec["loads"].get(marker), str) and bool(spec["loads"][marker]), "exit marker missing")
    for level, key in (("data", "operations"), ("tools", "calls")):
        entry = spec[level]
        if "deferred" in entry:
            continue
        require(isinstance(entry.get(key), list), "compat calls missing: " + level)
        for call in entry[key]:
            require(isinstance(call, dict) and isinstance(call.get("tool"), str)
                    and isinstance(call.get("arguments", {}), dict), "invalid compat call")
            require((isinstance(call.get("expect"), dict) and bool(call["expect"]))
                    or isinstance(call.get("error"), str), "compat call needs an expectation")
        if level == "data":
            require(any(c["tool"] in WRITES - {"scene_save"} for c in entry[key]), "data needs a tier-0 write")
            validate_data_calls(entry[key])
            require(isinstance(entry.get("files"), list) and bool(entry["files"])
                    and all(relative(p) for p in entry["files"]), "data files missing")
        elif not entry[key]:
            require(bool(entry.get("no_operations_reason", "").strip()), "empty tools need a reason")
    if "overlay" in spec["tools"]:
        overlay = spec["tools"]["overlay"]
        require(isinstance(overlay, dict) and relative(overlay.get("manifest")), "invalid overlay manifest")
        require((path / overlay["manifest"]).is_file(), "overlay fixture missing")
        if "refused_manifest" in overlay:
            require(relative(overlay["refused_manifest"]) and (path / overlay["refused_manifest"]).is_file()
                    and type(overlay.get("refused_count")) is int and overlay["refused_count"] > 0,
                    "invalid refused overlay fixture")
        require(isinstance(overlay.get("inventory"), list) and bool(overlay["inventory"])
                and all(isinstance(row, dict) and set(row) == {"class", "method"}
                        and all(isinstance(v, str) and v for v in row.values()) for row in overlay["inventory"]),
                "overlay needs expected inventory methods")
        require(any(c["tool"].startswith(spec["group"] + "_") for c in spec["tools"]["calls"]),
                "overlay needs a generated tool call")
    if "no_runtime_surface" in spec["game"]:
        require(isinstance(spec["game"]["no_runtime_surface"], str) and bool(spec["game"]["no_runtime_surface"].strip()),
                "no_runtime_surface needs a reason")
        require(not spec["game"].get("expect", {}).get("calls"), "no_runtime_surface cannot expect game calls")
    require(spec["game"].get("mode", "data") in {"data", "gpu"}, "unknown game mode")
    if "deferred" not in spec["game"]:
        require(isinstance(spec["game"].get("arguments"), dict)
                and isinstance(spec["game"].get("expect"), dict) and bool(spec["game"]["expect"]), "game run missing")
    if "prints" in spec["game"]:
        require(isinstance(spec["game"]["prints"], list) and bool(spec["game"]["prints"])
                and all(isinstance(line, str) and line.strip() and "\n" not in line and "\r" not in line
                        for line in spec["game"]["prints"]), "invalid expected game prints")
    load_adapters(spec, path)
    return spec


def inputs(cfg, spec):
    """[compat] <id>.<input>; default addon container; legacy Cubism remains supported."""
    found = {}
    for name, entry in spec["inputs"].items():
        override = cfg.get("compat", spec["id"] + "." + name, "")
        if override:
            path = Path(override)
        elif spec["id"] == "cubism":
            import os
            legacy = os.environ.get("RAH_CUBISM_" + name.upper()) or cfg.get("cubism", name, "")
            path = Path(legacy) if legacy else cfg.work / "compat" / spec["id"] / name
        else:
            path = cfg.work / "compat" / spec["id"] / name
        if name == "addon" and (path / spec["addon"]).is_dir():
            path /= spec["addon"]
        if (not path.is_dir() or not all(any(f.is_file() for f in path.glob(p)) for p in entry["files"])
                or not all((path / p).is_dir() for p in entry.get("directories", []))):
            return None
        if name == "model" and spec["id"] == "cubism" and len(list(path.glob("*.model3.json"))) != 1:
            return None
        found[name] = path
    return found


def prepare(h, spec, supplied, project):
    if spec["id"] == "cubism":
        source = h.cubism_project(project, supplied["addon"], supplied["model"])
        return {"$model": source}
    shutil.copytree(ROOT / spec["id"] / "project", project)
    shutil.copytree(supplied["addon"], project / "addons" / spec["addon"],
                    ignore=shutil.ignore_patterns(".git", ".godot", "__pycache__"))
    for name, entry in spec["inputs"].items():
        if name != "addon" and "destination" in entry:
            shutil.copytree(supplied[name], project / entry["destination"],
                            ignore=shutil.ignore_patterns(".git", ".godot", "__pycache__"))
    return {}


def expand(value, variables):
    if isinstance(value, str):
        return variables.get(value, value)
    if isinstance(value, list):
        return [expand(v, variables) for v in value]
    if isinstance(value, dict):
        return {k: expand(v, variables) for k, v in value.items()}
    return value


def phase(h, exe, project, env, spec, editor, notes, flavor="stock"):
    marker = spec["loads"]["editor_marker" if editor else "game_marker"]
    cmd = [str(exe), "--headless", "--audio-driver", "Dummy", "--path", str(project), "--quit-after", "10000"]
    if editor:
        cmd.append("--editor")
    code, output = h.run_bounded(cmd, project, env, 120, merge_output=True)
    return h.addons_stock_exit(code, flavor, marker in output.splitlines(), output,
                               flavor + " " + ("editor" if editor else "game"), notes, marker=marker,
                               identity=rah_crashes.addon_identity(project, (spec["addon"],)))


def stock_project(h, cfg, root, spec, supplied):
    notes = []
    for attempt in range(3):
        project = root / ("stock-project-" + str(attempt))
        variables = prepare(h, spec, supplied, project)
        env = h.isolated_env(root / ("stock-user-" + str(attempt)))
        count = len(notes)
        problems = []
        for editor in (True, False):
            problems = phase(h, cfg.work / "stock" / h.CONSOLE_EXE, project, env, spec, editor, notes)
            if problems:
                break
            if editor:
                entries = [p for p in spec["inputs"]["addon"]["files"] if p.endswith(".gdextension")]
                if not spec["_plugin_enabled"]:
                    extension_list = project / ".godot/extension_list.cfg"
                    loaded = extension_list.read_text(encoding="utf-8") if extension_list.is_file() else ""
                    require(any("res://addons/" + spec["addon"] + "/" + entry in loaded.splitlines() for entry in entries), "fixture did not load the declared addon extension")
        if not problems:
            return project, variables
        if len(notes) == count or attempt == 2:
            raise CompatFailure("; ".join(problems))
    raise CompatFailure("stock attempts exhausted")


def call(h, client, entry, variables):
    name = entry["tool"]
    reply = h.addons_request(client, "tools/call", {"name": name, "arguments": expand(entry.get("arguments", {}), variables)})
    require(not h.protocol_has_path(reply, name == "host_info"), "compat reply contains a local path")
    try:
        value = h.addons_reply(reply, entry.get("error"))
    except h.AddonsFailure as error:
        details = h.protocol_error_details(reply.get("result", {}))
        message = " ".join(block.get("text", "") for block in reply.get("result", {}).get("content", []))
        raise CompatFailure(name + ": " + str(error) + "; "
                            + h.addons_stock_diagnostic(message[:1000] or json.dumps(details))) from None
    require("expect" not in entry or subset(value, expand(entry["expect"], variables)), name + " result differs")
    if "error" not in entry:
        require(not value.get("errors") and not value.get("warnings") and not value.get("new_warnings"), name + " diagnostics differ")
    return value


def dump(h, cfg, root, source, spec, flavor, files):
    """Load saved files without entering scene trees; compare identical dumper output."""
    notes = []
    for attempt in range(3 if flavor == "stock" else 1):
        project = root / (flavor + "-dump-" + str(attempt))
        shutil.copytree(source, project, ignore=shutil.ignore_patterns(".rah", ".git"))
        helper = project / ".rah_dump"
        helper.mkdir(exist_ok=True)
        script = (h.REPO / "tools/rah_scene_dump.gd").read_text(encoding="utf-8")
        marker = "RAH compat dump quit"
        script = script.replace("\tquit(1 if _failed else 0)", '\tprint("' + marker + '")\n\tquit(1 if _failed else 0)')
        (helper / "rah_scene_dump.gd").write_text(script, encoding="utf-8")
        (helper / ".gdignore").write_bytes(b"")
        env = h.isolated_env(root / (flavor + "-dump-user-" + str(attempt)))
        cmd = [str(cfg.work / flavor / h.CONSOLE_EXE), "--headless", "--audio-driver", "Dummy",
               "--path", str(project), "--quit-after", "2", "--script", "res://.rah_dump/rah_scene_dump.gd",
               "--", "--output", "res://.rah_dump/dump.json", *("res://" + p for p in files)]
        code, output = h.run_bounded(cmd, project, env, 120, merge_output=True)
        count = len(notes)
        problems = h.addons_stock_exit(code, flavor, marker in output.splitlines(), output,
                                       flavor + " data dump", notes, marker=marker,
                                       identity=rah_crashes.addon_identity(project, (spec["addon"],)))
        if not problems:
            value = json.loads((helper / "dump.json").read_text(encoding="utf-8"))
            require(not h.protocol_has_path(value), "data dump contains a local path")
            return value
        if len(notes) == count or attempt == 2:
            raise CompatFailure("; ".join(problems))
    raise CompatFailure("data dump attempts exhausted")


def overlay_manifest(h, client, spec, workspace, group):
    """Exercise drafting/pinning without writing anything into the upstream add-on."""
    require(group.get("manifest") == "missing" and group.get("overlay") == "missing",
            "overlay test must start without a manifest")
    entry = spec["tools"]["overlay"]
    addon = spec["group"]
    inventory = []
    offset = 0
    while True:
        draft = call(h, client, {"tool": "addons_manifest_draft", "arguments": {
            "addon": addon, "limit": 100, "offset": offset}, "expect": {
                "addon": addon, "coverage": "calls the method, not the add-on's button"}}, {})
        rows = draft.get("inventory", [])
        require(bool(rows) and draft.get("total", 0) >= offset + len(rows), "empty or invalid draft page")
        require(all(row.get("signature") and "docs" in row and "side_effects" in row for row in rows),
                "draft method metadata missing")
        inventory.extend(rows)
        offset += len(rows)
        if not draft.get("truncated"):
            require(offset == draft["total"], "draft inventory incomplete")
            break
    require(all(any(subset(actual, expected) for actual in inventory) for expected in entry["inventory"]),
            "draft omitted expected extension methods")
    names = sorted({c["tool"] for c in spec["tools"]["calls"] if c["tool"] not in READBACKS})
    path = "res://rah/addons/" + addon + "/rah_tools.cfg"
    if "refused_manifest" in entry:
        text = (ROOT / spec["id"] / entry["refused_manifest"]).read_text(encoding="utf-8")
        before = h.protocol_snapshot(workspace)
        refused = call(h, client, {"tool": "addons_manifest_save", "arguments": {
            "addon": addon, "text": text}, "expect": {"written": False, "accepted": []}}, {})
        require(len(refused.get("rejected", [])) == entry["refused_count"], "overlay refusals differ")
        require(h.protocol_snapshot(workspace) == before, "refused overlay changed project files")
    text = (ROOT / spec["id"] / entry["manifest"]).read_text(encoding="utf-8")
    for tool, args in (("addons_manifest_save", {"addon": addon, "text": text}),
                       ("addons_manifest_pin", {"addon": addon})):
        before = h.protocol_snapshot(workspace)
        value = call(h, client, {"tool": tool, "arguments": args, "expect": {
            "written": True, "path": path, "rejected": []}}, {})
        require(sorted(value.get("accepted", [])) == names, "overlay accepted tools differ")
        require(not h.edit_transaction_problems(value, before, h.protocol_snapshot(workspace)),
                "overlay transaction differs")
    saved = (workspace / path.removeprefix("res://")).read_text(encoding="utf-8")
    require(saved.count("pin=") == len(names), "overlay pins missing")
    require(not (workspace / "addons" / spec["addon"] / "rah_tools.cfg").exists(),
            "overlay wrote an add-on manifest")
    handoff = h.addons_call(client, "handoff_prepare")
    require(path in {row.get("path") for row in handoff.get("changes", [])}, "handoff omitted overlay")


def editor_tools(h, client, spec, variables, workspace, project):
    entry = spec["tools"]
    rows = h.addons_call(client, "addons_list")["value"]
    groups = [r for r in rows if r["id"] == spec["group"]]
    require(len(groups) == 1, "compat addon group missing or duplicated")
    group = groups[0]
    require(group.get("enabled") is False, "compat group must start hidden")
    if "overlay" in entry:
        overlay_manifest(h, client, spec, workspace, group)
    if entry.get("supplemental") == "cubism":
        h.cubism_checks(client, workspace, project, variables["$model"])
        h.addons_call(client, "addons_disable", {"addons": [spec["group"]]}, changed=True)
    h.addons_call(client, "addons_enable", {"addons": [spec["group"]]}, changed=True)
    # Manifest entries are generated lazily when the group is first enabled.
    rows = h.addons_call(client, "addons_list")["value"]
    groups = [r for r in rows if r["id"] == spec["group"]]
    require(len(groups) == 1 and groups[0].get("enabled") is True, "enabled compat group missing")
    group = groups[0]
    require(not group.get("stale") and not group.get("rejected") and not group.get("unpinned"),
            "compat manifest entries rejected, stale or unpinned")
    require(not group.get("scan_limited"), "incomplete: side-effect rescan was cut short (scan_limited)")
    names = {c["tool"] for c in entry["calls"] if c["tool"] not in READBACKS}
    require(names == set(group["tools"]), "spec must cover every shipped editor tool")
    if not names:
        require(h.addons_call(client, "addons_list")["value"] == rows, "empty addon report is inconsistent")
        return
    descriptors = h.addons_listing(client)
    for operation in entry["calls"]:
        if operation["tool"] in READBACKS:
            # Core readbacks check an add-on tool's effect; they need an expectation.
            require(bool(operation.get("expect")), "tools readback needs an expected value")
            call(h, client, operation, variables)
            continue
        descriptor = descriptors[operation["tool"]]
        requirements = set(descriptor.get("_meta", {}).get("rah/requires", []))
        require(not requirements & DENY or operation.get("error") == "denied", "risky tool must be tested for denial")
        require(operation.get("error") != "denied" or bool(requirements & DENY), "denied tool must declare a denied capability")
        if "requires" in operation:
            require(requirements == set(operation["requires"]), "tool capability declarations differ")
        call(h, client, operation, variables)


def failure_codes(value):
    """Every code of a structured failure, outermost first."""
    found = []
    if isinstance(value, dict):
        if isinstance(value.get("code"), str):
            found.append(value["code"])
        for item in value.values():
            found.extend(failure_codes(item))
    elif isinstance(value, list):
        for item in value:
            found.extend(failure_codes(item))
    return found


def adapter_failure(details, label):
    """Name the failure by a fixed code; server text never reaches the report."""
    codes = failure_codes(details)
    known = [code for code in ADAPTER_FAILURES if code in codes]
    other = [code for code in codes if re.fullmatch(r"[a-z_]{1,40}", code)]
    raise CompatFailure(label + ": " + (known or other[-1:] or ["failed"])[0])


def adapter_job(h, client, tool, arguments):
    """Run a long-running adapter tool to the end of its job: (result, None) or (None, failure details)."""
    started = call(h, client, {"tool": tool, "arguments": arguments}, {})
    job = started.get("job")
    require(job is not None and not isinstance(job, bool), tool + " returned no job")
    deadline = time.monotonic() + ADAPTER_JOB_SECONDS
    while call(h, client, {"tool": "job_status", "arguments": {"job": job}}, {}).get("state") == "running":
        require(time.monotonic() < deadline, tool + " job deadline exceeded")
        time.sleep(0.25)
    reply = h.addons_request(client, "tools/call", {"name": "job_result", "arguments": {"job": job}})
    require(not h.protocol_has_path(reply), "compat reply contains a local path")
    result = reply.get("result", {})
    if "error" in reply or result.get("isError") is True or not isinstance(result.get("structuredContent"), dict):
        return None, h.protocol_error_details(result)
    return result["structuredContent"], None


def adapter_draft(h, client, group):
    """The add-on's owned roots and drivable controls, complete and unambiguous."""
    controls, offset = [], 0
    while True:
        page = call(h, client, {"tool": "addons_adapter_draft", "arguments": {
            "addon": group, "limit": 500, "offset": offset}, "expect": {"addon": group}}, {})
        rows = page.get("controls")
        require(isinstance(rows, list) and isinstance(page.get("roots"), list)
                and type(page.get("total")) is int and page["total"] >= offset + len(rows), "adapter draft page invalid")
        require(not page.get("refused") and not page.get("inventory_truncated"),
                "adapter draft refused or truncated controls")
        controls.extend(rows)
        offset += len(rows)
        if not page.get("truncated"):
            require(offset == page["total"], "adapter draft inventory incomplete")
            return page["roots"], controls
        require(bool(rows), "adapter draft page empty")


def adapter_target(recording, target, roots, controls):
    """Resolve a recording locator against the draft; a missing path is found by class and text."""
    root = target["root"]
    if root in recording.get("lazy_roots", []):
        return dict(target)  # Exists only once the editor state is applied; the replay resolves it.
    if root.startswith("$"):
        want = recording["roots"][root]
        matches = [r for r in roots if r.get("kind") == want["kind"] and r.get("class") == want["class"]]
        require(len(matches) == 1 and isinstance(matches[0].get("id"), str), "adapter root missing or ambiguous in draft")
        root = matches[0]["id"]
    matches = [c["locator"] for c in controls if isinstance(c, dict) and isinstance(c.get("locator"), dict)
               and c["locator"].get("root") == root and c["locator"].get("class") == target["class"]
               and ("text" not in target or c["locator"].get("text") == target["text"])
               and ("path" not in target or c["locator"].get("path", ".") == target["path"])]
    require(len(matches) == 1, "adapter control missing or ambiguous in draft")
    resolved = {"root": root, "path": matches[0].get("path", "."), "class": target["class"]}
    if "text" in target:
        resolved["text"] = target["text"]
    return resolved


def adapter_arguments(recording, variables, roots, controls):
    """addons_adapter_record arguments; $ placeholders are filled here, in memory only."""
    steps = []
    for step in recording["steps"]:
        step = dict(step)
        if "target" in step:
            step["target"] = adapter_target(recording, step["target"], roots, controls)
        steps.append(step)
    arguments = {"addon": recording["group"], "op": recording["op"], "steps": steps,
                 "samples": recording["samples"], "declared_requires": recording.get("requires", [])}
    for key in ("description", "base", "isolation", "timeout_s", "route_policy", "inputs", "arg_kinds", "method_args",
                "declared_read_only", "equivalence_ignore", "compare", "editor_state", "dialogs"):
        if key in recording:
            arguments[key] = recording[key]
    if "binding" in recording:
        arguments["binding"] = adapter_binding(recording)
    if "context" in recording:
        arguments["mode"] = recording["context"]  # The replay editor's data or gpu mode.
    return expand(arguments, variables)


def adapters_stage(h, client, spec, variables, workspace):
    """Record, save and verify every recording of the spec in the replay sandbox."""
    recordings = spec.get("_adapters", [])
    if "no_recordings_reason" in spec["adapters"]:
        return
    group = spec["group"]
    roots, controls = adapter_draft(h, client, group)
    for recording in recordings:
        op = recording["op"]
        label = "adapter " + op
        expected_route = recording.get("route", "method" if recording["mode"] == "differential" else "button")
        result, failure = adapter_job(h, client, "addons_adapter_record",
                                      adapter_arguments(recording, variables, roots, controls))
        if failure is not None:
            adapter_failure(failure, label + " record")
        require(result.get("addon") == group and result.get("op") == op and isinstance(result.get("staging"), str),
                label + " record result differs")
        # Measured requirements: a child process or a write outside the workspace must have been declared.
        measured = result.get("requires")
        require(isinstance(measured, list) and not set(measured) & NO_RECORDING
                and set(measured) == set(recording.get("requires", [])), label + " measured an undeclared requirement")
        reports = result.get("samples")
        require(isinstance(reports, list) and [r.get("sample") for r in reports] == [s["name"] for s in recording["samples"]]
                and all(r.get("ok") is True for r in reports), label + " samples differ")
        require(result.get("route") == expected_route, label + " route differs")
        if recording["mode"] == "differential":
            comparisons = result.get("comparisons")
            require(isinstance(comparisons, list) and len(comparisons) == len(reports), label + " comparisons missing")
            if expected_route == "method":
                require(result.get("equivalent") is True and all(
                    c.get("equivalent") is True and not c.get("differences") for c in comparisons),
                    label + " button and method differ")
        before = h.protocol_snapshot(workspace)
        saved = call(h, client, {"tool": "addons_adapter_save", "arguments": {
            "addon": group, "staging": result["staging"]}, "expect": {
                "written": True, "target": "project", "op": op, "route": expected_route, "shadowed": False}}, {})
        require(not h.edit_transaction_problems(saved, before, h.protocol_snapshot(workspace)),
                label + " save transaction differs")
        for sample in recording["samples"]:
            try:
                stored = json.loads((workspace / "rah/adapters" / group / op / (sample["name"] + ".json"))
                                    .read_text(encoding="utf-8"))
            except (OSError, ValueError):
                raise CompatFailure(label + " saved recording missing") from None
            require(isinstance(stored, dict) and not h.protocol_has_path(stored), label + " saved recording has a local path")
            started = stored.get("side_effects", {}).get("process", {}).get("started", 0)
            require(started == 0, label + " started an undeclared external process")
            if "expect" in recording:
                require(golden_subset(stored.get("outcome"), expand(recording["expect"], variables)),
                        label + " outcome differs from the golden expectation")
    # One replay verifies every saved op: the same state a version change of the add-on would re-check.
    result, failure = adapter_job(h, client, "addons_adapter_verify", {"addon": group})
    if failure is not None:
        adapter_failure(failure, "adapter verify")
    states = {row.get("op"): row.get("state") for row in result.get("ops", []) if isinstance(row, dict)}
    for recording in recordings:
        state = states.get(recording["op"])
        if state != "verified":
            raise CompatFailure("adapter " + recording["op"] + " verify: "
                                + (state if isinstance(state, str) and re.fullmatch(r"[a-z_]{1,40}", state) else "missing"))
    require(result.get("replay") == "done", "adapter verify replay did not finish")


def check_prints(value, expected):
    # Debugger output batches prints differently between runs; compare actual lines.
    lines = iter("\n".join(value.get("log", [])).splitlines())
    require(all(any(line == message for line in lines) for message in expected),
            "game output missing expected ordered prints")


def run_one(h, cfg, tmp, spec):
    supplied = inputs(cfg, spec)
    if supplied is None:
        return ["not run: inputs missing"], []
    root = tmp / ("compat-" + spec["id"])
    root.mkdir()
    client = None
    observer = None
    problems, completed = [], []
    stage = "loads"
    try:
        project, variables = stock_project(h, cfg, root, spec, supplied)
        initial = h.protocol_snapshot(project)
        if spec["game"].get("mode") == "gpu":
            import rah_gpu
            observer = rah_gpu.WindowObserver()
        client = h.start_client(cfg, project, root / "data", "gate-compat-" + spec["id"],
                                env_overlay={"RAH_TEST_TOOLS": "1"}, test_tools=True,
                                deny=",".join(sorted(DENY)), mode=spec["game"].get("mode", "data"))
        if observer is not None:
            observer.set_root(client.proc.pid, client.job.handle)
        require("result" in h.initialize(client), "compat initialization failed")
        info = h.addons_call(client, "host_info")
        require(info.get("ready") is True, "compat editor not ready")
        workspace = Path(info["project"]["path"])
        if "overlay" in spec["tools"]:
            notices = [n for n in info.get("notices", []) if n.get("addon") == spec["group"]]
            require(len(notices) == 1 and subset(notices[0], {
                "kind": "manifest_missing", "tool": "addons_manifest_draft"}), "first-load extension notice missing")
            require("notices" not in h.addons_call(client, "host_info"), "first-load notice repeated")
        addon_initial = h.protocol_snapshot(workspace / "addons" / spec["addon"])
        completed.append("loads")
        for level in LEVELS[1:]:
            stage = level
            entry = spec[level]
            if "deferred" in entry:
                completed.append(level + " deferred (GPU): " + entry["deferred"])
                problems.append("incomplete: " + level + " deferred (GPU): " + entry["deferred"])
                continue
            if level == "data":
                baseline = h.protocol_snapshot(workspace)
                for operation in entry["operations"]:
                    before = h.protocol_snapshot(workspace)
                    value = call(h, client, operation, variables)
                    if operation["tool"] in WRITES:
                        require(not h.edit_transaction_problems(value, before, h.protocol_snapshot(workspace)),
                                "tier-0 transaction differs")
                after = h.protocol_snapshot(workspace)
                require(all(p in after and after[p] != baseline.get(p) for p in entry["files"]), "data files unchanged or missing")
                handoff = h.addons_call(client, "handoff_prepare")
                changed = {row.get("path") for row in handoff.get("changes", [])}
                require({"res://" + p for p in entry["files"]} <= changed, "handoff omitted data changes")
                rah_dump = dump(h, cfg, root, workspace, spec, "rah", entry["files"])
                stock_dump = dump(h, cfg, root, workspace, spec, "stock", entry["files"])
                require(rah_dump == stock_dump, "saved stock structure differs")
            elif level == "tools":
                editor_tools(h, client, spec, variables, workspace, project)
                completed.append(level)
                # Button recordings run after the tools they are compared with, before the game.
                stage = "adapters"
                adapters_stage(h, client, spec, variables, workspace)
                completed.append("adapters")
                continue
            else:
                value = call(h, client, {"tool": "game_run", **entry}, variables)
                require(value.get("exit_code") == 0 and value.get("errors") == [] and value.get("warnings") == [], "offline game failed")
                check_prints(value, entry.get("prints", []))
                expected_calls = entry.get("expect", {}).get("calls", [])
                require(set(value.get("game_tools", [])) == {c["tool"] for c in expected_calls}, "spec must cover every game tool")
            completed.append(level)
        require(h.protocol_snapshot(workspace / "addons" / spec["addon"]) == addon_initial,
                "compat changed upstream add-on bytes")
        require(h.protocol_snapshot(project) == initial, "compat changed source fixture copy")
        stage = "shutdown"
    except (CompatFailure, h.AddonsFailure) as error:
        problems.append(stage + ": " + str(error))
    except Exception as error:
        # The type names the failure without echoing values that may hold paths.
        problems.append(stage + ": compat operation failed (" + type(error).__name__ + ")")
    finally:
        if client is not None:
            try:
                if observer is not None:
                    observer.forget_job(client.job.handle)
                require(client.close() == 0, "compat launcher shutdown failed")
                h.cubism_rah_diagnostics(root / "data", client.stderr)
            except (CompatFailure, h.AddonsFailure) as error:
                problems.append(str(error).replace("Cubism", "compat"))
            except Exception:
                problems.append("compat diagnostics collection failed")
    if observer is not None:
        try:
            problems.extend(observer.close().problems())
        except Exception:
            problems.append("window observation failed")
    return problems, completed


def run(h, cfg, tmp, identifier=None, *, alias=None):
    identifiers = [identifier] if identifier is not None else sorted(p.parent.name for p in ROOT.glob("*/spec.json"))
    if not identifiers:
        h.record("compat", False, "compat specs missing")
    for name in identifiers:
        label = alias or ("compat:" + name if isinstance(name, str) and re.fullmatch(r"[a-z0-9_]+", name) else "compat:<invalid>")
        try:
            spec = load_spec(name)
            problems, completed = run_one(h, cfg, tmp, spec)
            if not problems and any(level not in completed for level in LEVELS + ("adapters",)):
                problems.append("incomplete: not every level ran")
            # A spec that only declared why nothing is recordable replayed no adapter recording.
            recorded = len(spec.get("_adapters", []))
            adapter_label = "adapters (" + str(recorded) + " verified)" if recorded else "adapters: none"
            summary = ", ".join(adapter_label if level == "adapters" else level for level in completed) + " pass (offline)"
            if "no_runtime_surface" in spec.get("game", {}):
                # The game level then proves only that games run cleanly with the add-on installed.
                summary += "; game: no runtime surface, clean run with the add-on installed"
            h.record(label, not problems, "; ".join(problems) if problems else summary)
        except CompatFailure as error:
            h.record(label, False, str(error))
        except Exception:
            h.record(label, False, "compat setup failed")
