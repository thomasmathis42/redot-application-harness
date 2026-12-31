"""Optional Cubism compatibility gate (private inputs required)."""

from __future__ import annotations

from pathlib import Path
import json
import os
import re
import shutil

import rah_build  # noqa: E402
import rah_crashes  # noqa: E402

from .common import CONSOLE_EXE, REPO, isolated_env, run_bounded
from .protocol import protocol_snapshot
from .edit import edit_transaction_problems
from .addons import AddonsFailure, addons_call, addons_listing, addons_request, addons_require, addons_stock_exit

CUBISM_TOOLS = {"cubism_" + name for name in
                ("inspect_source", "inspect_resource", "validate_export", "import_model")}

CUBISM_OPTIONS = {"validation/strict_optional_files": False, "motions/import_manifest_motions": True,
                  "expressions/import": True, "rendering/mask_quality": 1,
                  "rendering/premultiplied_alpha": False, "motions/convert_to_redot_animation": False}


def cubism_inputs(cfg) -> tuple[Path, Path] | None:
    addon = (os.environ.get("RAH_CUBISM_ADDON") or cfg.get("cubism", "addon", "")
             or str(cfg.work / "compat/cubism/addon/gd_cubism"))
    model = os.environ.get("RAH_CUBISM_MODEL") or cfg.get("cubism", "model", "")
    if not addon or not model:
        return None
    addon, model = Path(addon), Path(model)
    library = addon / "bin" / "libgd_cubism.windows.debug.x86_64.dll"
    required = ("gd_cubism.gdextension", "plugin.cfg", "rah_plugin.gd", "rah_tools.cfg")
    if (not library.is_file() or not all((addon / name).is_file() for name in required)
            or not all((addon / name).is_dir() for name in ("res", "editor")) or not model.is_dir()):
        return None
    if len(list(model.glob("*.model3.json"))) != 1:
        return None
    return addon, model


def cubism_project(project: Path, addon: Path, model: Path) -> str:
    """Private inputs enter temporary gate copies only, never a tracked fixture."""
    project.mkdir(parents=True)
    target = project / "addons/gd_cubism"
    target.mkdir(parents=True)
    for name in ("res", "editor"):
        shutil.copytree(addon / name, target / name,
                        ignore=shutil.ignore_patterns("*.import", "*.uid", "__pycache__"))
    for name in ("gd_cubism.gdextension", "plugin.cfg", "rah_plugin.gd", "rah_tools.cfg"):
        shutil.copyfile(addon / name, target / name)
    (target / "bin").mkdir()
    library = "libgd_cubism.windows.debug.x86_64.dll"
    shutil.copyfile(addon / "bin" / library, target / "bin" / library)
    shutil.copytree(model, project / "model", ignore=shutil.ignore_patterns(".godot", "*.import", "*.uid"))
    source = "res://model/" + next(model.glob("*.model3.json")).name
    (project / "fixture.json").write_text(json.dumps({"model": source}), encoding="utf-8")
    shutil.copytree(REPO / "tests/compat/cubism/project", project, dirs_exist_ok=True)
    return source


def cubism_schemas(tools: dict) -> None:
    addons_require(CUBISM_TOOLS <= tools.keys(), "Cubism tools missing")
    for name in sorted(CUBISM_TOOLS):
        descriptor = tools[name]
        schema = descriptor.get("inputSchema", {})
        write = name == "cubism_import_model"
        fields = {"path", "destination", "options"} if write else {"path"}
        addons_require(schema.get("type") == "object" and schema.get("additionalProperties") is False
                       and set(schema.get("properties", {})) == fields, "Cubism schema fields differ")
        addons_require(set(schema.get("required", [])) == ({"path", "destination"} if write else {"path"}),
                       "Cubism required arguments differ")
        props = schema["properties"]
        addons_require(all(props[key].get("type") == "string" for key in fields - {"options"}),
                       "Cubism path type differs")
        hints = descriptor.get("annotations", {})
        addons_require(("readOnlyHint" not in hints if write else hints.get("readOnlyHint") is True),
                       "Cubism write classification differs")
        addons_require(set(descriptor.get("_meta", {}).get("rah/contexts", [])) == {"data", "gpu", "live"}
                       and not descriptor.get("_meta", {}).get("rah/requires"), "Cubism context or capability differs")
        if write:
            options = props["options"]
            addons_require(options.get("type") == "object" and options.get("additionalProperties") is False
                           and not options.get("required")
                           and set(options.get("properties", {})) == set(CUBISM_OPTIONS), "Cubism option schema differs")
            for key, default in CUBISM_OPTIONS.items():
                option = options["properties"][key]
                addons_require(option.get("type") == ("integer" if type(default) is int else "boolean")
                               and type(option.get("default")) is type(default) and option["default"] == default,
                               "Cubism option type or default differs")
            addons_require(options["properties"]["rendering/mask_quality"].get("enum") == [0, 1, 2]
                           and options["properties"]["motions/convert_to_redot_animation"].get("enum") == [False],
                           "Cubism option enum differs")


def cubism_transaction(data: dict, before: dict, after: dict, destination: str = "agent-model.res") -> None:
    addons_require(not edit_transaction_problems(data, before, after), "Cubism transaction envelope differs")
    added = set(after) - set(before)
    addons_require(before.get(destination) != after.get(destination) and destination in after
                   and any(path.startswith("cubism_generated/textures/")
                   and path.endswith(".res") for path in added), "Cubism resource or generated sidecars missing")
    addons_require(all(after.get(path) == value for path, value in before.items() if path != destination),
                   "Cubism changed existing inputs")
    addons_require(not data.get("errors") and not data.get("warnings") and not data.get("new_warnings"),
                   "Cubism import diagnostics are not clean")


def cubism_stock_phase(exe, project, env, editor: bool, notes: list) -> list[str]:
    cmd = [str(exe), "--headless", "--audio-driver", "Dummy", "--path", str(project), "--quit-after", "10000"]
    if editor:
        cmd.append("--editor")
    code, output = run_bounded(cmd, project, env, 120, merge_output=True)
    marker = "Cubism gate editor quit" if editor else "Cubism gate game quit"
    return addons_stock_exit(code, "stock", marker in output.splitlines(), output,
                             "Cubism stock " + ("import" if editor else "game"), notes, marker=marker,
                             identity=rah_crashes.addon_identity(project, ("gd_cubism",)))


def cubism_stock(cfg, tmp: Path, inputs: tuple[Path, Path]) -> tuple[Path, str]:
    notes = []
    for attempt in range(3):
        project = tmp / ("cubism-project-" + str(attempt))
        source = cubism_project(project, *inputs)
        env = isolated_env(tmp / ("cubism-stock-user-" + str(attempt)))
        count = len(notes)
        problems = []
        for editor in (True, False):
            problems = cubism_stock_phase(cfg.work / "stock" / CONSOLE_EXE, project, env, editor, notes)
            if problems:
                break
        if not problems:
            return project, source
        # Only an unknown post-marker crash permits a retry. Retry
        # the whole stock sequence on fresh inputs, then use that copy in RAH.
        if len(notes) == count or attempt == 2:
            raise AddonsFailure("; ".join(problems))
    raise AddonsFailure("Cubism stock attempts exhausted")


def cubism_rah_diagnostics(data_root: Path, stderr: list[str]) -> None:
    """Full editor logs include startup and shutdown; there are no RAH allowances."""
    logs = list(data_root.rglob("sandbox-*.log"))
    addons_require(bool(logs), "Cubism editor diagnostics missing")
    outputs = [path.read_text(encoding="utf-8", errors="replace") for path in logs]
    outputs.append("\n".join(stderr))
    for output in outputs:
        clean = re.sub(r"\x1b\[[0-9;:]*m", "", output)
        diagnostic = re.search(r"\b(ERROR|WARNING|SCRIPT ERROR|SHADER ERROR)\b|Leaked instance|ObjectDB instances leaked",
                               clean, re.IGNORECASE)
        addons_require(diagnostic is None, "Cubism RAH session has errors or warnings")


def cubism_parent_listing(project: Path) -> dict:
    return {entry.name: entry.is_dir() for entry in project.parent.iterdir()}


def cubism_unchanged(workspace: Path, before: dict, parent: dict) -> None:
    addons_require(protocol_snapshot(workspace) == before, "Cubism call changed project bytes")
    addons_require(cubism_parent_listing(workspace) == parent, "Cubism call changed project parent listing")


def cubism_refused(reply: dict, *, protocol: bool = False) -> None:
    if protocol:
        addons_require(reply.get("error", {}).get("code") == -32602, "Cubism malformed call was not refused")
    else:
        addons_require("error" not in reply and reply.get("result", {}).get("isError") is True,
                       "Cubism invalid path was not refused")


def cubism_adversarial(c, workspace: Path, source: str) -> None:
    before, parent = protocol_snapshot(workspace), cubism_parent_listing(workspace)
    earlier = addons_call(c, "transaction_list", {"limit": 1000})["transactions"]
    for name in sorted(CUBISM_TOOLS):
        good = {"path": source if name.endswith(("source", "model")) else "res://baseline.res"}
        if name == "cubism_import_model":
            good["destination"] = "res://refused.res"
        malformed = [None, [], "invalid", {}, {**good, "path": 1}, {**good, "extra": True}]
        if name == "cubism_import_model":
            malformed += [{"path": source}, {**good, "destination": False}]
            malformed += [{**good, "options": value} for value in (None, [], True, "invalid")]
            malformed += [{**good, "options": options} for options in [
                {"unknown": True}, {"expressions/import": "false"}, {"rendering/mask_quality": 1.5},
                {"rendering/mask_quality": 3}, {"motions/convert_to_redot_animation": True}]]
        for arguments in malformed:
            cubism_refused(addons_request(c, "tools/call", {"name": name, "arguments": arguments}), protocol=True)
        suffix = ".model3.json" if name.endswith(("source", "model")) else ".res"
        for path in ("user://outside" + suffix, "../outside" + suffix, "res://../outside" + suffix,
                     str(workspace.parent / ("outside" + suffix)), "res://" + "a" * 4100 + suffix):
            cubism_refused(addons_request(c, "tools/call", {"name": name, "arguments": {**good, "path": path}}))
        if name == "cubism_import_model":
            for destination in ("user://outside.res", "res://../outside.res", str(workspace.parent / "outside.res")):
                cubism_refused(addons_request(c, "tools/call", {"name": name,
                    "arguments": {**good, "destination": destination}}))
    cubism_unchanged(workspace, before, parent)
    addons_require(addons_call(c, "transaction_list", {"limit": 1000})["transactions"] == earlier,
                   "Cubism refused calls left a transaction")


def cubism_failed_import(c, workspace: Path) -> None:
    before, parent = protocol_snapshot(workspace), cubism_parent_listing(workspace)
    earlier = addons_call(c, "transaction_list", {"limit": 1000})["transactions"]
    reply = addons_request(c, "tools/call", {"name": "cubism_import_model", "arguments": {
        "path": "res://model/missing.model3.json", "destination": "res://failed.res"}})
    cubism_refused(reply)
    cubism_unchanged(workspace, before, parent)
    addons_require(addons_call(c, "transaction_list", {"limit": 1000})["transactions"] == earlier,
                   "Cubism failed import left a transaction")


def cubism_lifecycle(c) -> None:
    # The fixture's script handler calls the existing EditorInterface plugin API.
    # There is no new general-purpose engine write or arbitrary dispatch route.
    addons_call(c, "addons_enable", {"addons": ["cubism_gate"]}, changed=True)
    disabled = addons_call(c, "cubism_gate_set_plugin", {"enabled": False}, changed=True)
    addons_require(disabled.get("enabled") is False and disabled.get("saved") is True, "Cubism plugin did not disable")
    addons_require(not CUBISM_TOOLS & addons_listing(c).keys(), "Disabled Cubism tools still visible")
    groups = addons_call(c, "addons_list")["value"]
    # The loaded GDExtension keeps an (empty) add-on group; the opt-in plugin's tools must be gone.
    addons_require(all(not row.get("tools") and not row.get("generated") for row in groups if row.get("id") == "cubism"),
                   "Disabled Cubism group still has tools")
    for name in sorted(CUBISM_TOOLS):
        cubism_refused(addons_request(c, "tools/call", {"name": name, "arguments": {}}), protocol=True)
    enabled = addons_call(c, "cubism_gate_set_plugin", {"enabled": True}, changed=True)
    addons_require(enabled.get("enabled") is True and enabled.get("saved") is True, "Cubism plugin did not re-enable")
    addons_require(not CUBISM_TOOLS & addons_listing(c).keys(), "Re-enabled Cubism group bypassed visibility opt-in")
    addons_call(c, "addons_enable", {"addons": ["cubism"]}, changed=True)
    cubism_schemas(addons_listing(c))


def cubism_checks(c, workspace: Path, project: Path, source: str) -> None:
    """Supplement the spec with every original Cubism schema/lifecycle/adversarial check."""
    fixture = protocol_snapshot(project)
    stage = "group and schemas"
    try:
        stage = "group and schemas"
        addons_require(not CUBISM_TOOLS & addons_listing(c).keys(), "Cubism initially visible")
        addons_call(c, "addons_enable", {"addons": ["cubism"]}, changed=True)
        cubism_schemas(addons_listing(c))
        groups = addons_call(c, "addons_list")["value"]
        matches = [row for row in groups if row.get("id") == "cubism"]
        addons_require(len(matches) == 1 and matches[0].get("enabled") is True
                       and set(matches[0].get("tools", [])) == CUBISM_TOOLS, "Cubism group membership differs")
        stage = "plugin lifecycle"
        cubism_lifecycle(c)
        before = protocol_snapshot(workspace)
        parent = cubism_parent_listing(workspace)
        source_parent = cubism_parent_listing(project)
        stage = "read tools"
        inspected = addons_call(c, "cubism_inspect_source", {"path": source})
        addons_require(inspected.get("ok") is True and inspected.get("path") == source
                       and inspected.get("dependency_count", 0) > 0 and len(inspected.get("dependencies", [])) <= 32,
                       "Cubism source summary differs")
        summary = addons_call(c, "cubism_inspect_resource", {"path": "res://baseline.res"})
        addons_require(summary.get("ok") is True and summary.get("source") == source
                       and summary.get("texture_count", 0) > 0, "Cubism resource summary differs")
        validation = addons_call(c, "cubism_validate_export", {"path": "res://baseline.res"})
        addons_require(validation.get("ok") is True and not validation.get("diagnostics")
                       and validation.get("raw_file_count", 0) > 0 and len(validation.get("raw_hashes", {})) <= 32,
                       "Cubism export validation failed")
        cubism_unchanged(workspace, before, parent)
        addons_require(cubism_parent_listing(project) == source_parent, "Cubism reads changed source parent listing")
        stage = "adversarial protocol and paths"
        cubism_adversarial(c, workspace, source)
        stage = "failed import rollback"
        cubism_failed_import(c, workspace)
        stage = "import and exact revert"
        options = {"rendering/mask_quality": 2, "rendering/premultiplied_alpha": True,
                   "motions/import_manifest_motions": False, "expressions/import": False}
        data = addons_call(c, "cubism_import_model", {"path": source, "destination": "res://agent-model.res", "options": options})
        addons_require(data.get("ok") is True and all(data.get("options", {}).get(key) == value
                       for key, value in options.items()), "Cubism import result differs")
        cubism_transaction(data, before, protocol_snapshot(workspace))
        summary = addons_call(c, "cubism_inspect_resource", {"path": "res://agent-model.res"})
        addons_require(summary.get("ok") is True and summary.get("motion_group_count") == 0
                       and summary.get("expression_count") == 0 and all(summary.get("import_options", {}).get(key) == value
                       for key, value in options.items()), "Cubism imported options differ")
        addons_call(c, "transaction_revert", {"id": data["transaction"]["id"]})
        addons_require(protocol_snapshot(workspace) == before, "Cubism exact revert differs")
        stage = "overwrite and exact revert"
        original = (workspace / "baseline.res").read_bytes()
        data = addons_call(c, "cubism_import_model", {"path": source, "destination": "res://baseline.res", "options": options})
        addons_require(data.get("ok") is True, "Cubism overwrite failed")
        cubism_transaction(data, before, protocol_snapshot(workspace), "baseline.res")
        addons_call(c, "transaction_revert", {"id": data["transaction"]["id"]})
        addons_require((workspace / "baseline.res").read_bytes() == original, "Cubism original destination bytes differ")
        addons_require(protocol_snapshot(workspace) == before, "Cubism overwrite revert differs")
        addons_require(protocol_snapshot(project) == fixture, "Cubism source project changed")
    except AddonsFailure as error:
        raise AddonsFailure(stage + ": " + str(error)) from None


def gate_cubism(cfg: rah_build.Config, tmp: Path) -> None:
    import rah_compat
    import rah_gates
    rah_compat.run(rah_gates, cfg, tmp, "cubism", alias="cubism")
