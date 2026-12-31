"""Differential gate: stock parity for scene, file, animation and tier-0 operations."""

from __future__ import annotations

from pathlib import Path
import concurrent.futures
import json
import os
import re
import time

import rah_build  # noqa: E402
import rah_diff  # noqa: E402
import rah_reference  # noqa: E402

from .common import CONSOLE_EXE, REPO, canonical, initialize, isolated_env, record, start_client
from .protocol import protocol_error_details, protocol_has_path, protocol_snapshot
from .nodes import nodes_history_state

DIFFERENTIAL_ROOT = REPO / "tests/differential"

DIFFERENTIAL_DECISIONS = {"M2-OPS-D2", "M2-OPS-D4", "E20", "M6C-D1", "M6C-D2", "M6C-D3", "M6C-D4", "M6C-D5", "M6C-D6", "M6C-D7", "M6C-D8", "M6C-D9", "M6C-D10", "M6C-D11", "M6C-D12", "M6C-D13", "M6C-D14", "M6C-D15", "M6C-D17", "M6C-D18", "M6C-D19", "M6C-D20", "M6C-D21", "M6C-D22", "M6C-D23", "M6C-D24", "M6C-D25", "M6C-D26", "M6C-D27", "M6C-D28", "M6C-D29", "M6C-D30", "M6C-D31", "M6C-D32", "M6C-D33", "M6C-D34", "M6C-D35", "M6C-D36", "E28", "RAH-X27", "RAH-X28"}

# File operations touch the whole project; their procedure metadata is filed under the project settings.
FILE_CASE_LABEL = "res://project.godot"


class DifferentialFailure(RuntimeError):
    """Only fixed, path-free gate labels may be reported from this exception."""


def differential_tool(case: dict) -> str:
    """The RAH tool a case calls: node operations are node_<operation>, the animation, art and tile operations are tools."""
    tools = rah_reference.ANIMATION_OPERATIONS + rah_reference.ART_OPERATIONS + rah_reference.TILE_OPERATIONS
    return case["operation"] if case["operation"] in tools else "node_" + case["operation"]


def differential_prepare(data: dict, case: dict, project: Path) -> dict[str, bytes]:
    """Pin settings before import, in the disposable copy only."""
    rah_reference.prepare_project(data, case, project)
    return rah_reference.project_files(project)


def differential_history(case: dict, label: str, golden: dict, actual: dict, rules: list):
    saves = [s for s in golden["driver"]["steps"] if s["op"] == "save" and s.get("label") == label]
    if len(saves) != 1:
        raise DifferentialFailure("reference history unavailable")
    reference = saves[0]["history"]
    expected = nodes_history_state(reference)
    external_atlas = case["operation"] in rah_reference.TILE_SET_OPERATIONS and rah_reference.tile_history_rah(case) == "global"
    if external_atlas or (case.get("tier0") and case["operation"] == "resource_set_property" and
                          case["arguments"]["path"].endswith((".tres", ".res"))):
        actual = actual["global"]
    observed = nodes_history_state(actual)
    if external_atlas or case["id"] in ("resource-script-edit", "resource-dynamic-edit"):
        # The comparison rule is pointer-based. Pin its direction and labels too.
        if expected[2] != (label != "undo") or observed[2]:
            raise DifferentialFailure(label + ": external resource save point differs")
    if case["id"] == "unique-same-name-noop" and expected != ([], -1, False):
        raise DifferentialFailure("reference no-op recorded an action")
    if case["id"] == "plain-add-explicit-name":
        actions, position, unsaved = expected
        if actions != ["Create Node", "Rename Node"] or position not in (-1, 1):
            raise DifferentialFailure("named-add reference undo contract differs")
        mapped = (["Create Node"], 0 if position == 1 else -1, unsaved)
        if observed != mapped:
            raise DifferentialFailure(label + ": named-add history mapping differs")
    result = rah_diff.compare_structures(dict(zip(("actions", "position", "unsaved"), expected)),
                                         dict(zip(("actions", "position", "unsaved"), observed)),
                                         case=case["id"], file=case["scene"], expected=rules)
    return result


SPRITE_FRAMES_WRITE_OPERATIONS = (
    "sprite_frames_add_from_sheet",
    "sprite_frames_animation_add",
    "sprite_frames_animation_set",
)


def differential_selection(case: dict, label: str, golden: dict, actual: dict, rules: list,
                           initial_selection: list[str] | None = None):
    """Compare the editor's node selection after an operation, undo or redo with the reference's.

    The selection is a set of scene-relative paths (both sides sort them). Fail closed when either
    side does not report one: a golden without a selection must be regenerated.

    For successful SpriteFrames write cases (M6C-D22), RAH must leave the selection unchanged from
    right after opening the scene (across the call, undo and redo); the approved difference applies
    only when the reference selected exactly the requested node."""
    saves = [s for s in golden["driver"]["steps"] if s["op"] == "save" and s.get("label") == label]
    if len(saves) != 1 or not _selection_list(saves[0].get("selection")):
        raise DifferentialFailure("reference selection unavailable")
    if not _selection_list(actual.get("selection")):
        raise DifferentialFailure("editor selection unavailable")
    expected_selection = sorted(saves[0]["selection"])
    actual_selection = sorted(actual["selection"])
    if case.get("operation") in SPRITE_FRAMES_WRITE_OPERATIONS and case.get("expected") == "ok":
        if not _selection_list(initial_selection):
            raise DifferentialFailure("initial editor selection unavailable")
        baseline_selection = sorted(initial_selection)
        if actual_selection != baseline_selection:
            return rah_diff.compare_structures({"selection_baseline": baseline_selection},
                                               {"selection_baseline": actual_selection},
                                               case=case["id"], file=case["scene"], expected=rules)
        target = case.get("arguments", {}).get("node")
        if expected_selection == [target] and actual_selection != expected_selection:
            return rah_diff.compare_structures({"selection_unchanged": "reference_selects_target"},
                                               {"selection_unchanged": "rah_preserves_selection"},
                                               case=case["id"], file=case["scene"], expected=rules)
    return rah_diff.compare_structures({"selection": expected_selection}, {"selection": actual_selection},
                                       case=case["id"], file=case["scene"], expected=rules)


def _selection_list(value) -> bool:
    return isinstance(value, list) and all(isinstance(v, str) for v in value)


def differential_golden(root: Path, case: dict, index: dict, data: dict | None = None) -> dict:
    golden = json.loads((root / case["id"] / "result.json").read_text(encoding="utf-8"))
    if case["operation"] in rah_reference.TILE_OPERATIONS and not isinstance(golden.get("driver", {}).get("stock_exit_bypassed"), bool):
        raise DifferentialFailure("tile golden does not say whether the stock exit was bypassed (E42): regenerate it")
    labels = {"op", "undo", "redo"} if case.get("undo_redo") else {"op"}
    if case["expected"] != "ok":
        labels = set()
    entry = index["cases"][case["id"]]
    if (golden.get("schema_version") != 1
            or golden.get("step_plan_sha256") != rah_reference.step_plan_hash(data or rah_reference.load_cases(), case)
            or golden.get("case") != case["id"]
            or golden.get("scene") != case["scene"] or golden.get("operation") != case["operation"]
            or golden.get("expected") != case["expected"] or golden.get("exit_code") != 0
            or golden.get("problems") or entry.get("problems")
            or golden.get("driver", {}).get("ok") is not True
            or golden.get("status") not in ({"ok", "noop"} if labels else {"refused"})
            or entry.get("status") != golden.get("status")
            or set(golden.get("labels", {})) != labels or set(entry.get("labels", [])) != labels):
        raise DifferentialFailure("golden metadata differs from case")
    return golden


def differential_compare(data: dict, case: dict, label: str, golden: dict,
                         original: dict, workspace: Path, stock: Path, work: Path,
                         rules: list, golden_root: Path = DIFFERENTIAL_ROOT / "golden") -> tuple[list[str], set[rah_diff.ExpectedDifference]]:
    """Require exact bytes and stock-reader structures; normalize diagnostics only."""
    files, deleted = rah_reference.changed_files(rah_reference.project_files(workspace), original)
    expected_paths = golden["labels"][label]["files"]
    expected_deleted = golden["labels"][label].get("deleted", [])
    # ReplaceFileW can briefly expose a backup next to a freshly reimported
    # sidecar. Read the whole project again, never filter the backup out.
    if os.name == "nt" and any(re.search(r"\.import~RF[0-9a-fA-F]{8}\.TMP$", p)
                               for p in set(files) - set(expected_paths)):
        time.sleep(0.1)
        files, deleted = rah_reference.changed_files(rah_reference.project_files(workspace), original)
    if deleted != expected_deleted or set(files) != set(expected_paths):
        # File operations create, remove and move files; name the paths (all res://) to review them.
        return [label + ": changed file set differs: unexpected "
                + ", ".join(sorted(set(files) - set(expected_paths) | set(deleted) - set(expected_deleted))[:8])
                + "; missing " + ", ".join(sorted(set(expected_paths) - set(files) | set(expected_deleted) - set(deleted))[:8])], set()
    folder = golden_root / case["id"] / label
    reference = {p: (folder / rah_reference.golden_name(p)).read_bytes() for p in expected_paths}
    # Run the same stock reader on BOTH raw sides; also verify the committed dump.
    dumps = []
    for side, saved in (("stock", reference), ("rah", files)):
        dump, error = rah_reference.dump_structures(stock, data, workspace / ".godot", saved,
                                                   work / side, isolated_env(work / side / "user"), case,
                                                   deleted if case["operation"] in rah_reference.FILE_OPERATIONS else ())
        if error or dump is None or dump.get("schema_version") != 1 or set(dump.get("files", {})) != {p for p in saved if p.endswith(rah_reference.RESOURCE_SUFFIXES)}:
            return [label + ": stock dumper failed"], set()
        dumps.append(dump["files"])
    committed = json.loads((folder / "dump.json").read_text(encoding="utf-8"))
    if committed.get("schema_version") != 1 or committed.get("files") != dumps[0]:
        return [label + ": golden structural dump differs"], set()
    problems, matched = [], set()
    for path in sorted(reference):
        try:
            reference[path].decode("utf-8")
            files[path].decode("utf-8")
        except UnicodeDecodeError:
            # Binary assets (textures, binary resources) are compared byte for byte; no rule can cover them.
            if reference[path] != files[path]:
                problems.append(label + ": " + path + " binary bytes differ")
            continue
        comparison = rah_diff.compare(reference[path], files[path], before_dump=dumps[0].get(path), after_dump=dumps[1].get(path),
                                      case=case["id"], file=path, expected=rules)
        matched.update(comparison.matched_entries)
        if not comparison.ok:
            # Inputs have passed the comparator's path validation. Keep output bounded,
            # and reject machine identifiers too before displaying diagnostic values.
            normalized_equal = (rah_diff.normalize_tscn(reference[path], original.get(path)) ==
                                rah_diff.normalize_tscn(files[path], original.get(path)))
            details = ["raw bytes differ (normalization diagnostic: " + ("equal" if normalized_equal else "different") + ")"] if reference[path] != files[path] else []
            details += ["structural " + d.pointer + ": " + json.dumps(d.before, sort_keys=True)
                       + " -> " + json.dumps(d.after, sort_keys=True)
                       for d in comparison.unexpected_structural[:2]]
            details += [s.rstrip() for s in comparison.unexpected_lines[:6]]
            detail = label + ": " + path + " " + " | ".join(details)
            if rah_reference.path_problems(detail, rah_reference.machine_needles()):
                detail = label + ": comparison differs (diagnostic withheld)"
            problems.append(detail[:1400])
    return problems, matched


def differential_case(cfg: rah_build.Config, tmp: Path, data: dict, case: dict,
                      index: dict, rules: list) -> dict:
    outcome = {"id": case["id"], "operation": case["operation"], "status": "failed",
               "problems": [], "matched_ids": set(), "rule_counts": {}}
    problems = outcome["problems"]
    work = tmp / case["id"]
    c, workspace, baseline = None, None, None

    def call(name, arguments=None, error=None):
        reply = c.request("tools/call", {"name": name, "arguments": arguments or {}},
                          timeout=900 if name == "host_info" else 120)
        if protocol_has_path(reply, name == "host_info"):
            raise DifferentialFailure("tool reply leaks path")
        result = reply.get("result", {})
        if error:
            details = protocol_error_details(result)
            if "error" in reply or result.get("isError") is not True or details.get("code") != error:
                raise DifferentialFailure("refusal code differs")
            return details
        if "error" in reply or result.get("isError") is True:
            raise DifferentialFailure(name + " call failed")
        content = result.get("structuredContent")
        if not isinstance(content, dict):
            raise DifferentialFailure(name + " result unavailable")
        return content

    def use(entries):
        for entry in entries:
            outcome["matched_ids"].add(entry.id)
            outcome["rule_counts"][entry] = outcome["rule_counts"].get(entry, 0) + 1

    golden = None
    try:
        golden = differential_golden(DIFFERENTIAL_ROOT / "golden", case, index, data)
        project = rah_reference.fresh_project(data, work / "project", case)
        original = differential_prepare(data, case, project)
        source = protocol_snapshot(project)
        c = start_client(cfg, project, work / "data", "gate-differential")
        initialize(c)
        info = call("host_info")
        value = info.get("project", {}).get("path")
        if (info.get("ready") is not True or not isinstance(value, str) or not Path(value).is_dir()
                or canonical(value) == canonical(project)):
            raise DifferentialFailure("sandbox workspace unavailable")
        workspace = Path(value)
        baseline = protocol_snapshot(workspace)
        if (any(baseline.get(p) != digest for p, digest in source.items())
                or any(not p.endswith((".uid", ".import")) for p in baseline.keys() - source.keys())):
            raise DifferentialFailure("import changed fixture content")
        call("scene_open", {"path": case["scene"]})
        initial_state = call("editor_history", {"scene": case["scene"]})
        history = nodes_history_state(initial_state)
        global_history = nodes_history_state(initial_state["global"]) if isinstance(initial_state.get("global"), dict) else None
        if history != ([], -1, False) or protocol_snapshot(workspace) != baseline:
            raise DifferentialFailure("fresh scene baseline differs")
        if not case.get("tier0") and not _selection_list(initial_state.get("selection")):
            raise DifferentialFailure("editor selection unavailable")
        initial_selection = sorted(initial_state["selection"]) if _selection_list(initial_state.get("selection")) else None
        args = {**case["arguments"], "scene": case["scene"], "save": True}
        if case["operation"] in rah_reference.TILE_SET_OPERATIONS:
            args.pop("scene")  # A TileSet is named by path; the scene only gives the editor a scene to show.
        if case["expected"] != "ok":
            affected = set(args.get("nodes", [args.get("node", args.get("parent", "."))]))
            affected.update(path.rsplit("/", 1)[0] if "/" in path else "." for path in list(affected) if path != ".")
            live = {path: call("node_get_property", {"scene": case["scene"], "node": path, "property": "name"})["value"]
                    for path in sorted(affected)}
            details = call(differential_tool(case), args, case["expected"])
            for path, name in live.items():
                if call("node_get_property", {"scene": case["scene"], "node": path, "property": "name"}).get("value") != name:
                    problems.append("refusal changed live name or parent: " + path)
            scenes = call("scene_list_open").get("scenes", [])
            scene_states = [s for s in scenes if s.get("path") == case["scene"]]
            if len(scene_states) != 1 or scene_states[0].get("unsaved") is not False:
                problems.append("refusal left scene unsaved or closed")
            if "expected_reason" not in case or details.get("reason") != case["expected_reason"]:
                problems.append("refusal reason differs")
            after = call("editor_history", {"scene": case["scene"]})
            if nodes_history_state(after) != history:
                problems.append("refusal changed editor history")
            if global_history is None or not isinstance(after.get("global"), dict) or nodes_history_state(after["global"]) != global_history:
                problems.append("refusal changed or hid the global editor history")
            if protocol_snapshot(workspace) != baseline:
                problems.append("refusal changed workspace")
            guards = [s["guard"] for s in golden["driver"]["steps"] if s.get("status") == "refused" and "guard" in s]
            if guards:
                # A RAH guard the editor's own flow lacks (decisions M6C-D1..D3): the reference
                # recorded the guard without running the stock handler. The refusal itself was
                # checked above; the reference's guard must name RAH's reason, and the pair is
                # an approved procedure difference.
                if guards != [details.get("reason") or details.get("code")]:
                    problems.append("reference guard differs from the refusal reason")
                comparison = rah_diff.compare_structures({"guard": guards[0]}, {"guard": "rah_refuses_" + str(details.get("reason") or details.get("code"))},
                                                         case=case["id"], file=case["scene"], expected=rules)
                if not comparison.ok:
                    problems.append("guard refusal difference lacks approved rule")
                if not problems:
                    use(comparison.matched_entries)
            probes = [s for s in golden["driver"]["steps"] if s["op"] == "sprite_art_confirm" and "stock_convert" in s]
            if probes:
                # E36: the stock Convert commands skip Change Type's checks; the reference ran the stock command on a
                # node Change Type refuses, and it was permitted (then undone). RAH refuses (M6C-D17).
                if probes[0]["stock_convert"] != "permits":
                    problems.append("reference Convert did not permit the operation")
                comparison = rah_diff.compare_structures({"stock_convert": probes[0]["stock_convert"]},
                                                         {"stock_convert": "rah_refuses"}, case=case["id"], file=case["scene"], expected=rules)
                if not comparison.ok:
                    problems.append("Convert refusal difference lacks approved rule")
                if not problems:
                    use(comparison.matched_entries)
            if case.get("expected_reason") == "root" and case["operation"] == "delete":
                probes = [s for s in golden["driver"]["steps"] if s["op"] == "delete"]
                if len(probes) != 1 or probes[0].get("root_delete") != "stock_permits":
                    raise DifferentialFailure("stock root-delete evidence unavailable")
                comparison = rah_diff.compare_structures({"root_delete": probes[0]["root_delete"]},
                                                         {"root_delete": "rah_refuses"}, case=case["id"], file=case["scene"], expected=rules)
                if not comparison.ok:
                    problems.append("root refusal difference lacks approved rule")
                if not problems:
                    use(comparison.matched_entries)
        else:
            if case.get("tier0"):
                args = dict(case["arguments"])
                name = "node_set_property" if case["operation"] == "set_property" else case["operation"]
                if name == "node_set_property":
                    args["scene"] = case["scene"]
                call(name, args)
            else:
                call(differential_tool(case), args)
            labels = ["op", "undo", "redo"] if case.get("undo_redo") else ["op"]
            for label in labels:
                if label != "op":
                    undo_args = {"scene": case["scene"], "save": True}
                    if case.get("tier0") and case["operation"] == "resource_set_property" and args["path"].endswith((".tres", ".res")):
                        undo_args["resource"] = args["path"]
                    elif case["operation"] in rah_reference.TILE_SET_OPERATIONS and rah_reference.tile_history_rah(case) == "global":
                        undo_args["resource"] = args["path"]  # A .tres TileSet's undo is in the global history.
                    call("editor_" + label, undo_args)
                state = call("editor_history", {"scene": case["scene"]})
                comparison = differential_history(case, label, golden, state, rules)
                if not comparison.ok:
                    problems.append(label + ": editor history differs: " + json.dumps([dict(pointer=d.pointer, before=d.before, after=d.after) for d in comparison.unexpected_structural]))
                use(comparison.matched_entries)
                if not case.get("tier0"):
                    # The editor selection the operation, undo and redo leave, as the person sees it.
                    comparison = differential_selection(case, label, golden, state, rules, initial_selection=initial_selection)
                    if not comparison.ok:
                        problems.append(label + ": editor selection differs: " + json.dumps([dict(pointer=d.pointer, before=d.before, after=d.after) for d in comparison.unexpected_structural]))
                    use(comparison.matched_entries)
                found, matched = differential_compare(data, case, label, golden, original, workspace,
                                                      cfg.work / "stock", work / label, rules)
                problems.extend(found)
                use(matched)
        if protocol_snapshot(project) != source:
            problems.append("source fixture copy changed")
    except DifferentialFailure as error:
        problems.append(str(error))
    except Exception:  # Never print transport/OS exception values, which can contain paths.
        problems.append("case execution failed")
    finally:
        if c is not None:
            if workspace is not None and baseline is not None:
                try:
                    call("transaction_revert", {"to": 0})
                    if protocol_snapshot(workspace) != baseline:
                        problems.append("revert bytes differ")
                    call("scene_close", {"path": case["scene"], "discard": True})
                    if protocol_snapshot(workspace) != baseline:
                        problems.append("close changed baseline")
                except Exception:
                    problems.append("revert or close failed")
            try:
                if c.close() != 0:
                    problems.append("launcher shutdown failed")
                # Read complete logs AFTER shutdown, catching startup, late and exit
                # diagnostics as well as tool-time errors. No ring truncation loophole.
                logs = list((work / "data").glob("workspaces/*/*/logs/*"))
                if not logs:
                    problems.append("sandbox logs unavailable")
                diagnostics = []
                for log in sorted(logs):
                    if log.is_file():
                        text = log.read_text(encoding="utf-8", errors="replace")
                        diagnostics.extend(rah_reference.diagnostic_lines(text))
                        if re.search(r"the sandbox (stopped responding|exited during startup)", text):
                            problems.append("sandbox crashed or restarted")
                diagnostics.extend(rah_reference.diagnostic_lines("\n".join(c.stderr)))
                comparison = (rah_diff.compare_logs(golden["log"], diagnostics, case=case["id"],
                                                     file=case["scene"], expected=rules)
                              if golden is not None else None)
                if comparison is None or not comparison.ok:
                    problems.append("case diagnostics differ from golden: " + json.dumps(diagnostics))
                if comparison is not None:
                    use(comparison.matched_entries)
            except Exception:
                problems.append("shutdown or log inspection failed")
    if not problems:
        outcome["status"] = "refused" if case["expected"] != "ok" else "passed"
    return outcome


def differential_result_problems(expected: dict | None, result: dict) -> list[str]:
    """Check a case's `assert_result`: tool result fields (dotted keys) that no golden file can carry.

    A value is compared for equality; `{"contains": [...]}` requires every listed object to be a subset
    of some element of the list at that key. Used for advisory output such as the E26 reference list."""
    problems = []
    for key, want in sorted((expected or {}).items()):
        value = result
        for part in key.split("."):
            value = value.get(part) if isinstance(value, dict) else None
        if isinstance(want, dict) and "contains" in want:
            items = value if isinstance(value, list) else []
            for wanted in want["contains"]:
                if not any(isinstance(item, dict) and all(item.get(k) == v for k, v in wanted.items()) for item in items):
                    problems.append("result " + key + " lacks " + json.dumps(wanted, sort_keys=True))
        elif value != want:
            problems.append("result " + key + " is " + json.dumps(value)[:200] + ", expected " + json.dumps(want))
    return problems


def differential_file_case(cfg: rah_build.Config, tmp: Path, data: dict, case: dict,
                           index: dict, rules: list) -> dict:
    """A FileSystem dock operation (M6c step 4): whole-project comparison with the golden.

    The dock fixes up other files, so the comparison covers every created, changed and removed file
    (golden `labels.op.files` and `.deleted`), the open-scene state and the editor history the
    reference recorded after the operation. The dock records no editor undo; the revert check is
    the undo."""
    outcome = {"id": case["id"], "operation": case["operation"], "status": "failed",
               "problems": [], "matched_ids": set(), "rule_counts": {}}
    problems = outcome["problems"]
    work = tmp / case["id"]
    c, workspace, baseline = None, None, None
    root_file = FILE_CASE_LABEL

    def call(name, arguments=None, error=None):
        reply = c.request("tools/call", {"name": name, "arguments": arguments or {}},
                          timeout=900 if name == "host_info" else 180)
        if protocol_has_path(reply, name == "host_info"):
            raise DifferentialFailure("tool reply leaks path")
        result = reply.get("result", {})
        if error:
            details = protocol_error_details(result)
            if "error" in reply or result.get("isError") is not True or details.get("code") != error:
                raise DifferentialFailure("refusal code differs: expected " + error + ", got " + str(details.get("code")))
            return details
        if "error" in reply or result.get("isError") is True:
            raise DifferentialFailure(name + " call failed: " + json.dumps(protocol_error_details(result), sort_keys=True)[:600])
        content = result.get("structuredContent")
        if not isinstance(content, dict):
            raise DifferentialFailure(name + " result unavailable")
        return content

    def use(entries):
        for entry in entries:
            outcome["matched_ids"].add(entry.id)
            outcome["rule_counts"][entry] = outcome["rule_counts"].get(entry, 0) + 1

    def open_scenes():
        return [{"path": s["path"], "unsaved": s["unsaved"], "current": s["current"]}
                for s in call("scene_list_open").get("scenes", [])]

    golden = None
    try:
        golden = differential_golden(DIFFERENTIAL_ROOT / "golden", case, index, data)
        project = rah_reference.fresh_project(data, work / "project", case)
        original = differential_prepare(data, case, project)
        source = protocol_snapshot(project)
        c = start_client(cfg, project, work / "data", "gate-differential")
        initialize(c)
        info = call("host_info")
        value = info.get("project", {}).get("path")
        if (info.get("ready") is not True or not isinstance(value, str) or not Path(value).is_dir()
                or canonical(value) == canonical(project)):
            raise DifferentialFailure("sandbox workspace unavailable")
        workspace = Path(value)
        baseline = protocol_snapshot(workspace)
        if (any(baseline.get(p) != digest for p, digest in source.items())
                or any(not p.endswith((".uid", ".import")) for p in baseline.keys() - source.keys())):
            raise DifferentialFailure("import changed fixture content")
        if case["scene"]:
            call("scene_open", {"path": case["scene"]})
        scenes_before = open_scenes()
        history_before = call("transaction_list")
        tool = case["operation"]
        if case["expected"] != "ok":
            details = call(tool, case["arguments"], case["expected"])
            if "expected_reason" not in case or details.get("reason") != case["expected_reason"]:
                problems.append("refusal reason differs: " + str(details.get("reason")))
            if protocol_snapshot(workspace) != baseline:
                problems.append("refusal changed workspace")
            if call("transaction_list") != history_before:
                problems.append("refusal recorded a transaction")
            if open_scenes() != scenes_before:
                problems.append("refusal changed the open scenes")
            guards = [s["guard"] for s in golden["driver"]["steps"] if s.get("status") == "refused" and "guard" in s]
            if guards:
                # A RAH guard the dock lacks (decisions M6C-D5..D7): the reference recorded it
                # without running the stock handler. Its reason must be RAH's, and the pair is an
                # approved procedure difference.
                if guards != [details.get("reason") or details.get("code")]:
                    problems.append("reference guard differs from the refusal reason")
                comparison = rah_diff.compare_structures({"guard": guards[0]}, {"guard": "rah_refuses_" + str(details.get("reason") or details.get("code"))},
                                                         case=case["id"], file=root_file, expected=rules)
                if not comparison.ok:
                    problems.append("guard refusal difference lacks approved rule")
                if not problems:
                    use(comparison.matched_entries)
        else:
            result = call(tool, case["arguments"])
            transaction = result.get("transaction")
            if not isinstance(transaction, dict) or not transaction.get("changed"):
                problems.append("operation recorded no transaction")
            elif tool == "file_duplicate":
                label = golden["labels"]["op"]
                paths = transaction["changed"]
                if (not isinstance(paths, list) or not all(isinstance(p, str) for p in paths)
                        or sorted(paths) != sorted(label["files"] + label["deleted"])):
                    problems.append("duplicate transaction paths differ from golden")
            problems.extend(differential_result_problems(case.get("assert_result"), result))
            found, matched = differential_compare(data, case, "op", golden, original, workspace,
                                                  cfg.work / "stock", work / "op", rules)
            problems.extend(found)
            use(matched)
            snapshots = [s for s in golden["driver"]["steps"] if s["op"] == "snapshot" and s.get("label") == "op"]
            if len(snapshots) != 1:
                raise DifferentialFailure("reference snapshot unavailable")
            expected_scenes = snapshots[0].get("scenes", [])
            comparison = rah_diff.compare_structures(expected_scenes, open_scenes(), case=case["id"], file=root_file, expected=rules)
            if not comparison.ok:
                problems.append("open scenes differ: " + json.dumps([dict(pointer=d.pointer, before=d.before, after=d.after) for d in comparison.unexpected_structural])[:600])
            use(comparison.matched_entries)
            if "history" in snapshots[0]:
                current = [s["path"] for s in expected_scenes if s.get("current")]
                if len(current) != 1:
                    problems.append("reference has no current scene for its history")
                else:
                    state = nodes_history_state(call("editor_history", {"scene": current[0]}))
                    comparison = rah_diff.compare_structures(dict(zip(("actions", "position", "unsaved"), nodes_history_state(snapshots[0]["history"]))),
                                                             dict(zip(("actions", "position", "unsaved"), state)),
                                                             case=case["id"], file=root_file, expected=rules)
                    if not comparison.ok:
                        problems.append("editor history differs after the operation")
                    use(comparison.matched_entries)
        if protocol_snapshot(project) != source:
            problems.append("source fixture copy changed")
    except DifferentialFailure as error:
        problems.append(str(error))
    except Exception:  # Never print transport/OS exception values, which can contain paths.
        problems.append("case execution failed")
    finally:
        if c is not None:
            if workspace is not None and baseline is not None:
                try:
                    call("transaction_revert", {"to": 0, "discard": True})
                    if protocol_snapshot(workspace) != baseline:
                        problems.append("revert bytes differ")
                    for scene in open_scenes():
                        # Closing the last tab leaves an untitled scene behind; it has no file.
                        if scene["path"]:
                            call("scene_close", {"path": scene["path"], "discard": True})
                    if protocol_snapshot(workspace) != baseline:
                        problems.append("close changed baseline")
                except Exception:
                    problems.append("revert or close failed")
            try:
                if c.close() != 0:
                    problems.append("launcher shutdown failed")
                logs = list((work / "data").glob("workspaces/*/*/logs/*"))
                if not logs:
                    problems.append("sandbox logs unavailable")
                diagnostics = []
                for log in sorted(logs):
                    if log.is_file():
                        text = log.read_text(encoding="utf-8", errors="replace")
                        diagnostics.extend(rah_reference.diagnostic_lines(text))
                        if re.search(r"the sandbox (stopped responding|exited during startup)", text):
                            problems.append("sandbox crashed or restarted")
                diagnostics.extend(rah_reference.diagnostic_lines("\n".join(c.stderr)))
                comparison = (rah_diff.compare_logs(golden["log"], diagnostics, case=case["id"],
                                                     file=root_file, expected=rules)
                              if golden is not None else None)
                if comparison is None or not comparison.ok:
                    problems.append("case diagnostics differ from golden: " + json.dumps(diagnostics)[:1200])
                if comparison is not None:
                    use(comparison.matched_entries)
            except Exception:
                problems.append("shutdown or log inspection failed")
    if not problems:
        outcome["status"] = "refused" if case["expected"] != "ok" else "passed"
    return outcome


def differential_safety(cfg: rah_build.Config, tmp: Path, data: dict) -> list[str]:
    """Automatic rollback of file operations (M6c step 4 review round, findings 1, 2 and 5).

    The differential cases compare successful operations and refusals with the stock editor; they cannot
    reach a failure that happens after the dock has moved files. This suite uses the test tools'
    failure injection (`rah_test_inject`, sandbox started with `--test-tools`) on a copy of the file
    operation fixture and asserts what a person's work needs: nothing unsaved is lost, every byte comes
    back, and the advisory reference scan says what it could not read.

    1. A dirty open scene is renamed (or moved), then the call fails after the handler or after the dock
       call: the unsaved edit is still there, the tab is back at its original path, the files are as they
       were. A clean tab stays open at its original path. A successful rename of a dirty scene is not
       reverted over its edits without `discard`.
    2. An overwriting move of a same-size file with a preserved modification time, then a failure: both
       files come back byte for byte, also when the first restoration pass is disturbed.
    3. The reference scan lists a relative literal and names a text file over its size limit.
    4. A copied texture is indexed once, even in a new directory. Reverting or rejecting the
       copy restores the original files without reimporting a deleted source."""
    problems: list[str] = []
    work = tmp / "safety"
    c = None
    case = {"id": "safety", "fixture": "tests/fixtures/files", "scene": "", "arguments": {}}
    main = "res://main.tscn"

    def call(name, arguments=None, error=None):
        reply = c.request("tools/call", {"name": name, "arguments": arguments or {}},
                          timeout=900 if name == "host_info" else 180)
        if protocol_has_path(reply, name == "host_info"):
            raise DifferentialFailure("tool reply leaks path")
        result = reply.get("result", {})
        details = protocol_error_details(result)
        if error is not None:
            if "error" in reply or result.get("isError") is not True or details.get("code") != error:
                raise DifferentialFailure(name + ": expected " + error + ", got " + str(details.get("code")))
            return details
        if "error" in reply or result.get("isError") is True:
            raise DifferentialFailure(name + " call failed: " + str(details.get("code")))
        content = result.get("structuredContent")
        if not isinstance(content, dict):
            raise DifferentialFailure(name + " result unavailable")
        return content

    def scenes():
        return call("scene_list_open").get("scenes", [])

    try:
        project = rah_reference.fresh_project(data, work / "project", case)
        differential_prepare(data, case, project)
        for folder, name, text in (("stale/src", "item.txt", b"AAAAAAAA"), ("stale/dst", "item.txt", b"BBBBBBBB")):
            (project / folder).mkdir(parents=True)
            (project / folder / name).write_bytes(text)
        (project / "bulk").mkdir()
        (project / "bulk/log.txt").write_bytes(b"res://data/stats.tres\n" + b"padding " * 140000)
        c = start_client(cfg, project, work / "data", "gate-differential-safety",
                         env_overlay={"RAH_TEST_TOOLS": "1"}, test_tools=True)
        initialize(c)
        info = call("host_info")
        value = info.get("project", {}).get("path")
        if info.get("ready") is not True or not isinstance(value, str) or not Path(value).is_dir():
            raise DifferentialFailure("sandbox workspace unavailable")
        workspace = Path(value)
        original = protocol_snapshot(workspace)
        state = {"baseline": original, "history": call("transaction_list")}

        def unchanged(label):
            if protocol_snapshot(workspace) != state["baseline"]:
                problems.append(label + ": workspace bytes differ after the rollback")
            if call("transaction_list") != state["history"]:
                problems.append(label + ": a rolled-back call recorded a transaction")

        def inject(*points):
            call("rah_test_inject", {"point": "clear"})
            for point in points:
                call("rah_test_inject", {"point": point})

        def mark():
            state["baseline"] = protocol_snapshot(workspace)
            state["history"] = call("transaction_list")

        def reset():
            """Back to the session start, whatever a failed section left behind."""
            call("rah_test_inject", {"point": "clear"})
            call("transaction_revert", {"to": 0, "discard": True})
            for scene in scenes():
                if scene["path"]:
                    call("scene_close", {"path": scene["path"], "discard": True})
            if protocol_snapshot(workspace) != original:
                problems.append("reverting the session did not restore the original bytes")
            state["baseline"] = original
            state["history"] = call("transaction_list")

        def section(name, run):
            # One section's failure must not hide the others.
            try:
                run()
            except DifferentialFailure as error:
                problems.append(name + ": " + str(error))
            try:
                reset()
            except DifferentialFailure as error:
                problems.append(name + " cleanup: " + str(error))

        # 1. A dirty scene moved by an operation that then fails.
        def dirty_scene_section():
            call("scene_open", {"path": main})
            call("node_set_property", {"scene": main, "node": ".", "property": "z_index", "value": 7, "save": False})
            open_now = scenes()
            if [s["path"] for s in open_now] != [main] or open_now[0]["unsaved"] is not True:
                raise DifferentialFailure("the dirty scene did not open")
            mark()

            def dirty_kept(label, details, expect_unsaved=True):
                current = scenes()
                if [s["path"] for s in current] != [main]:
                    problems.append(label + ": the open scenes are not the original tab at its original path")
                elif current[0]["unsaved"] is not expect_unsaved:
                    problems.append(label + ": the tab's unsaved state changed")
                else:
                    value = call("node_get_property", {"scene": main, "node": ".", "property": "z_index"}).get("value")
                    if expect_unsaved and value != 7:
                        problems.append(label + ": the unsaved edit is gone")
                if details.get("stale_scenes") != ([main] if expect_unsaved else []):
                    problems.append(label + ": stale_scenes " + json.dumps(details.get("stale_scenes")))
                unchanged(label)

            inject("after_handler")
            details = call("file_rename", {"path": main, "name": "game.tscn"}, "invariant_failed")
            dirty_kept("dirty rename, rejected after the handler", details)
            inject("after_dock")
            details = call("file_move", {"paths": [main], "to": "res://legacy"}, "file_operation_failed")
            if details.get("files") != {main: "res://legacy/main.tscn"}:
                problems.append("failed move: the partial move map is missing")
            if details.get("scenes", {}).get("renamed") != [{"from": main, "to": "res://legacy/main.tscn"}]:
                problems.append("failed move: the open scene's new path is missing")
            dirty_kept("dirty move, failed after the dock", details)
            inject("after_dock")
            details = call("file_rename", {"path": main, "name": "game.tscn"}, "file_operation_failed")
            dirty_kept("dirty rename, failed after the dock", details)

            # A clean tab is given its path back and reloaded, not closed.
            call("scene_save", {"path": main})
            mark()
            inject("after_handler")
            details = call("file_rename", {"path": main, "name": "game.tscn"}, "invariant_failed")
            dirty_kept("clean rename, rejected after the handler", details, expect_unsaved=False)

            # A successful rename of a dirty scene keeps its edits; reverting needs the caller's say-so.
            call("node_set_property", {"scene": main, "node": ".", "property": "z_index", "value": 9, "save": False})
            result = call("file_rename", {"path": main, "name": "game.tscn"})
            game = "res://game.tscn"
            current = scenes()
            if [s["path"] for s in current] != [game] or current[0]["unsaved"] is not True:
                problems.append("successful dirty rename: the tab is not the renamed, still unsaved scene")
            if result.get("scenes", {}).get("renamed") != [{"from": main, "to": game}]:
                problems.append("successful dirty rename: the result lacks the new scene path")
            after_rename = protocol_snapshot(workspace)
            call("transaction_revert", {"to": 0}, "unsaved")
            if protocol_snapshot(workspace) != after_rename:
                problems.append("a refused revert changed the workspace")

        # 2. An overwriting move of a same-size file with the same old time stamp, then a failure.
        def stale_stamp_section():
            def prime():
                old = time.time() - 7200
                for name in ("stale/src/item.txt", "stale/dst/item.txt"):
                    os.utime(workspace / name, (old, old))
                # A write call scans the workspace: the stamps of both files are cached with their old time.
                call("rah_test_write", {"path": "res://stale/prime.txt", "text": "prime"})

            move = {"paths": ["res://stale/src/item.txt"], "to": "res://stale/dst", "overwrite": True}
            for label, points, code in (("overwrite failed after the dock", ("after_dock",), "file_operation_failed"),
                                        ("overwrite rejected after the handler", ("after_handler",), "invariant_failed"),
                                        ("overwrite rejected, first restoration disturbed", ("after_handler", "disturb_restore"), "invariant_failed")):
                prime()
                mark()
                inject(*points)
                details = call("file_move", move, code)
                if code == "file_operation_failed" and details.get("files") != {"res://stale/src/item.txt": "res://stale/dst/item.txt"}:
                    problems.append(label + ": the partial move map is missing")
                if "disturb_restore" in points and details.get("restore_passes") != 2:
                    problems.append(label + ": the second restoration pass did not run")
                if details.get("code") == "rollback_failed":
                    problems.append(label + ": the rollback failed")
                unchanged(label)
                if (workspace / "stale/dst/item.txt").read_bytes() != b"BBBBBBBB" or (workspace / "stale/src/item.txt").read_bytes() != b"AAAAAAAA":
                    problems.append(label + ": a file kept the wrong bytes")

        # 3. The advisory scan reports what it read and what it could not.
        def reference_scan_section():
            result = call("file_rename", {"path": "res://data/stats.tres", "name": "stats_v3.tres"})
            scan = result.get("unrewritten_references_scan", {})
            found = {(r.get("file"), r.get("spelling")) for r in result.get("unrewritten_references", [])}
            if ("res://scripts/loader.gd", "../data/stats.tres") not in found:
                problems.append("reference scan: the relative literal is not listed")
            if scan.get("incomplete") is not True or scan.get("skipped_files") != ["res://bulk/log.txt"] or scan.get("skipped_total") != 1:
                problems.append("reference scan: the oversized text file is not reported")
            if scan.get("limits", {}).get("max_file_bytes") != 1024 * 1024:
                problems.append("reference scan: the limits are not stated")

        def copy_section():
            # A new directory exercises the dock's queued file addition without a timing delay.
            def check_copy(target):
                args = {"path": "res://art/hero.png", "to": target}
                result = call("file_duplicate", args)
                files = call("file_list", {"pattern": "hero_copy.*"})["files"]
                if [f["path"] for f in files] != [target] or files[0].get("import_valid") is not True:
                    problems.append("copy: expected a single indexed texture and no indexed sidecar at " + target)
                call("transaction_revert", {"id": result["transaction"]["id"]})
                if protocol_snapshot(workspace) != original:
                    raise DifferentialFailure("revert left changes after a texture copy")

            check_copy("res://art/hero_copy.png")
            check_copy("res://fresh/hero_copy.png")
            for folder, point, code in (("copies", "after_dock", "file_operation_failed"),
                                        ("more", "after_handler", "invariant_failed")):
                target = f"res://{folder}/hero_copy.png"
                mark()
                inject(point)
                call("file_duplicate", {"path": "res://art/hero.png", "to": target}, code)
                unchanged("copy " + point)
                # Reusing a path after failure and after revert must still produce a single entry.
                check_copy(target)
                check_copy(target)

        section("dirty scenes", dirty_scene_section)
        section("stale stamps", stale_stamp_section)
        section("reference scan", reference_scan_section)
        section("texture copy", copy_section)
    except DifferentialFailure as error:
        problems.append(str(error))
    except Exception:  # Never print transport/OS exception values, which can contain paths.
        problems.append("safety suite execution failed")
    finally:
        if c is not None:
            try:
                if c.close() != 0:
                    problems.append("launcher shutdown failed")
                diagnostics = []
                for log in sorted((work / "data").glob("workspaces/*/*/logs/*")):
                    if log.is_file():
                        text = log.read_text(encoding="utf-8", errors="replace")
                        diagnostics.extend(rah_reference.diagnostic_lines(text))
                        if re.search(r"the sandbox (stopped responding|exited during startup)", text):
                            problems.append("sandbox crashed or restarted")
                diagnostics.extend(rah_reference.diagnostic_lines("\n".join(c.stderr)))
                if diagnostics:
                    problems.append("unexpected diagnostics: " + json.dumps(diagnostics)[:1200])
            except Exception:
                problems.append("shutdown or log inspection failed")
    return problems

ANIMATION_GUARD_SCENES = {
    # Both scenes are written in the form the editor saves them (rah_test_write refuses a text that a load and
    # save would change), so a change of the engine's scene format shows up here first.
    # The default library is an external resource, so a RESET animation could not be stored in this scene.
    "res://keys_external_reset.tscn": """[gd_scene load_steps=4 format=3]

[ext_resource type="AnimationLibrary" path="res://resources/external_animations.tres" id="1_library"]

[sub_resource type="Animation" id="Animation_walk"]
resource_name = "walk"
tracks/0/type = "value"
tracks/0/imported = false
tracks/0/enabled = true
tracks/0/path = NodePath("Sprite:position")
tracks/0/interp = 1
tracks/0/loop_wrap = true
tracks/0/keys = {
"times": PackedFloat32Array(0, 1),
"transitions": PackedFloat32Array(1, 1),
"update": 0,
"values": [Vector2(0, 0), Vector2(20, 0)]
}

[sub_resource type="AnimationLibrary" id="AnimationLibrary_mine"]
_data = {
&"walk": SubResource("Animation_walk")
}

[node name="Keys" type="Node2D"]

[node name="Sprite" type="Sprite2D" parent="."]

[node name="Player" type="AnimationPlayer" parent="."]
libraries/ = ExtResource("1_library")
libraries/mine = SubResource("AnimationLibrary_mine")
""",
    # Two players, each with a built-in animation, for the pinned Animation panel.
    "res://keys_two_players.tscn": """[gd_scene load_steps=5 format=3]

[sub_resource type="Animation" id="Animation_walk"]
resource_name = "walk"
tracks/0/type = "value"
tracks/0/imported = false
tracks/0/enabled = true
tracks/0/path = NodePath("Sprite:position")
tracks/0/interp = 1
tracks/0/loop_wrap = true
tracks/0/keys = {
"times": PackedFloat32Array(0, 1),
"transitions": PackedFloat32Array(1, 1),
"update": 0,
"values": [Vector2(0, 0), Vector2(20, 0)]
}

[sub_resource type="AnimationLibrary" id="AnimationLibrary_walk"]
_data = {
&"walk": SubResource("Animation_walk")
}

[sub_resource type="Animation" id="Animation_idle"]
resource_name = "idle"
tracks/0/type = "value"
tracks/0/imported = false
tracks/0/enabled = true
tracks/0/path = NodePath("Sprite:modulate")
tracks/0/interp = 1
tracks/0/loop_wrap = true
tracks/0/keys = {
"times": PackedFloat32Array(0),
"transitions": PackedFloat32Array(1),
"update": 0,
"values": [Color(1, 1, 1, 1)]
}

[sub_resource type="AnimationLibrary" id="AnimationLibrary_idle"]
_data = {
&"idle": SubResource("Animation_idle")
}

[node name="Keys" type="Node2D"]

[node name="Sprite" type="Sprite2D" parent="."]

[node name="Player" type="AnimationPlayer" parent="."]
libraries/ = SubResource("AnimationLibrary_walk")

[node name="Other" type="AnimationPlayer" parent="."]
libraries/ = SubResource("AnimationLibrary_idle")
""",
    # Built-in Bezier track with FREE handle modes and distinct, non-default handle coordinates
    # (exact dyadic floats so editor save round-trips cleanly) to prove exact-overlap undo restores them.
    "res://keys_bezier_guard.tscn": """[gd_scene load_steps=3 format=3]

[sub_resource type="Animation" id="Animation_walk"]
resource_name = "walk"
tracks/0/type = "bezier"
tracks/0/imported = false
tracks/0/enabled = true
tracks/0/path = NodePath("Sprite:rotation")
tracks/0/interp = 1
tracks/0/loop_wrap = true
tracks/0/keys = {
"handle_modes": PackedInt32Array(0, 0),
"points": PackedFloat32Array(0, -0.5, 0.125, 0.375, -0.25, 1, -0.75, 0.25, 0.5, -0.125),
"times": PackedFloat32Array(0, 1)
}

[sub_resource type="AnimationLibrary" id="AnimationLibrary_walk"]
_data = {
&"walk": SubResource("Animation_walk")
}

[node name="Keys" type="Node2D"]

[node name="Sprite" type="Sprite2D" parent="."]

[node name="Player" type="AnimationPlayer" parent="."]
libraries/ = SubResource("AnimationLibrary_walk")
""",
}


def differential_animation_guards(cfg: rah_build.Config, tmp: Path, data: dict) -> list[str]:
    """RAH-side checks of the animation key tools that the differential cases cannot make.

    The cases compare each operation with the stock editor and its undo with the stock undo; a refusal
    the panel has no control for (a pinned panel, a RESET animation outside the scene) has nothing to
    compare, and a golden never says whether undo returned the animation to what it was. This suite, in
    one sandbox on the shared fixture plus two scenes it writes, asserts:

    1. A scene with earlier unsaved edits keeps them in the file an animation call saves.
    2. An overwrite that lands exactly on a key (move and insert) is undone to the animations that an
       editor re-save of the untouched scene produces, byte for byte (the nodes they drive may differ:
       the panel applies the animation at time 0).
    3. A RESET answer whose animation would be stored outside the scene is refused (external_reset) and
       changes nothing.
    4. A call aimed at another player while the Animation panel is pinned to a player is refused
       (pinned) and changes nothing; once unpinned the same call works."""
    problems: list[str] = []
    work = tmp / "animation-guards"
    c = None
    case = {"id": "animation-guards", "scene": "", "arguments": {}}
    keys = "res://keys.tscn"

    def call(name, arguments=None, error=None):
        reply = c.request("tools/call", {"name": name, "arguments": arguments or {}},
                          timeout=900 if name == "host_info" else 180)
        if protocol_has_path(reply, name == "host_info"):
            raise DifferentialFailure("tool reply leaks path")
        result = reply.get("result", {})
        details = protocol_error_details(result)
        if error is not None:
            if "error" in reply or result.get("isError") is not True or details.get("code") != error:
                raise DifferentialFailure(name + ": expected " + error + ", got " + str(details.get("code")))
            return details
        if "error" in reply or result.get("isError") is True:
            raise DifferentialFailure(name + " call failed: " + str(details.get("code")))
        content = result.get("structuredContent")
        if not isinstance(content, dict):
            raise DifferentialFailure(name + " result unavailable")
        return content

    def scenes():
        return call("scene_list_open").get("scenes", [])

    def unsaved_states():
        # The editor may have other tabs open (the project's main scene); only the keyed scene counts.
        return [s["unsaved"] for s in scenes() if s["path"] == keys]

    def reset():
        call("transaction_revert", {"to": 0, "discard": True})
        for scene in scenes():
            if scene["path"]:
                call("scene_close", {"path": scene["path"], "discard": True})
        if protocol_snapshot(workspace) != original:
            problems.append("reverting the session did not restore the original bytes")

    def file_bytes(path):
        return (workspace / path.removeprefix("res://")).read_bytes()

    def section(name, run):
        try:
            run()
        except DifferentialFailure as error:
            problems.append(name + ": " + str(error))
        try:
            reset()
        except DifferentialFailure as error:
            problems.append(name + " cleanup: " + str(error))

    def position(**extra):
        arguments = {"scene": keys, "player": "Player", "animation": "walk", "nodes": ["Sprite"],
                     "property": "position", "reset": False, "save": True}
        arguments.update(extra)
        return arguments

    def unsaved_section():
        call("scene_open", {"path": keys})
        call("node_set_property", {"scene": keys, "node": "Label", "property": "text", "value": "earlier edit", "save": False})
        if unsaved_states() != [True]:
            raise DifferentialFailure("the scene did not hold the earlier edit")
        call("animation_key_insert", position(time=0.25))
        text = file_bytes("res://keys.tscn").decode("utf-8")
        if 'text = "earlier edit"' not in text:
            problems.append("unsaved edits: the earlier edit is missing from the saved scene")
        if "PackedFloat32Array(0, 0.25, 0.5, 1)" not in text:
            problems.append("unsaved edits: the new key is missing from the saved scene")
        if unsaved_states() != [False]:
            problems.append("unsaved edits: the scene is still unsaved after the call")

    def animation_text(path):
        """The animations, libraries and AnimationPlayer library bindings of a saved scene.
        Aiming the Animation panel at an animation applies its values at time 0 to the animated
        nodes, as in the stock editor, so those node properties may differ from the file before
        the call; the animations, libraries and AnimationPlayer bindings must not."""
        blocks = re.split(r"\n(?=\[)", file_bytes(path).decode("utf-8"))
        return [b for b in blocks if b.startswith(('[sub_resource type="Animation', '[ext_resource type="Animation'))
                or (b.startswith("[node ") and 'type="AnimationPlayer"' in b.splitlines()[0])]

    def exact_undo(label, operation, arguments, scene=keys):
        call("scene_open", {"path": scene})
        call("scene_save", {"path": scene})
        untouched = animation_text(scene)
        call(operation, arguments)
        if animation_text(scene) == untouched:
            problems.append(label + ": the operation changed nothing")
        call("editor_undo", {"scene": scene, "save": True})
        if animation_text(scene) != untouched:
            problems.append(label + ": undo did not return the animation to the untouched scene")
        call("editor_redo", {"scene": scene, "save": True})
        call("editor_undo", {"scene": scene, "save": True})
        if animation_text(scene) != untouched:
            problems.append(label + ": undo after redo did not return the animation to the untouched scene")
        if not untouched:
            problems.append(label + ": the scene holds no animation")

    def exact_move_section():
        exact_undo("exact overlap move", "animation_key_move",
                   {"scene": keys, "player": "Player", "animation": "walk", "keys": [{"track": 0, "time": 0}],
                    "offset": 0.5, "overwrite": True, "save": True})

    def exact_insert_section():
        exact_undo("exact overlap insert", "animation_key_insert", position(time=0.5, overwrite=True))

    def exact_bezier_move_section():
        # Bezier track with FREE handle modes (0, 0) and distinct non-default handle coordinates:
        # exact-overlap move must undo back to those exact coordinates (E34 notes non-free modes).
        scene = "res://keys_bezier_guard.tscn"
        call("rah_test_write", {"path": scene, "text": ANIMATION_GUARD_SCENES[scene]})
        exact_undo("exact overlap bezier move", "animation_key_move",
                   {"scene": scene, "player": "Player", "animation": "walk", "keys": [{"track": 0, "time": 0}],
                    "offset": 1.0, "overwrite": True, "save": True},
                   scene=scene)

    def external_reset_section():
        scene = "res://keys_external_reset.tscn"
        call("rah_test_write", {"path": scene, "text": ANIMATION_GUARD_SCENES[scene]})
        call("scene_open", {"path": scene})
        before = protocol_snapshot(workspace)
        details = call("animation_key_insert", {"scene": scene, "player": "Player", "animation": "mine/walk",
                                                "nodes": ["Sprite"], "property": "position", "time": 0.5,
                                                "reset": True, "save": True}, "not_editable")
        if details.get("reason") != "external_reset":
            problems.append("external RESET: refused with reason " + str(details.get("reason")))
        if protocol_snapshot(workspace) != before:
            problems.append("external RESET: the refusal changed files")
        history = call("editor_history", {"scene": scene})
        if history.get("actions") != [] or history.get("unsaved") is not False:
            problems.append("external RESET: the refusal left an action or unsaved edit")
        # Without RESET the same key goes in.
        call("animation_key_insert", {"scene": scene, "player": "Player", "animation": "mine/walk",
                                      "nodes": ["Sprite"], "property": "position", "time": 0.5,
                                      "reset": False, "save": True})

    def pinned_section():
        scene = "res://keys_two_players.tscn"
        call("rah_test_write", {"path": scene, "text": ANIMATION_GUARD_SCENES[scene]})
        call("scene_open", {"path": scene})
        try:
            # Aim the panel at the other player (an edit left unsaved), then pin it there.
            call("animation_key_insert", {"scene": scene, "player": "Other", "animation": "idle", "nodes": ["Sprite"],
                                          "property": "modulate", "time": 0.5, "reset": False, "save": False})
            if call("rah_test_animation_pin", {"pinned": True}).get("pinned") is not True:
                raise DifferentialFailure("the Animation panel did not pin")
            before = protocol_snapshot(workspace)
            history = call("editor_history", {"scene": scene})
            arguments = {"scene": scene, "player": "Player", "animation": "walk", "nodes": ["Sprite"],
                         "property": "position", "time": 0.5, "reset": False, "save": True}
            details = call("animation_key_insert", arguments, "not_editable")
            if details.get("reason") != "pinned":
                problems.append("pinned panel: insert refused with reason " + str(details.get("reason")))
            details = call("animation_key_delete", {"scene": scene, "player": "Player", "animation": "walk",
                                                    "keys": [{"track": 0, "time": 0}], "save": True}, "not_editable")
            if details.get("reason") != "pinned":
                problems.append("pinned panel: delete refused with reason " + str(details.get("reason")))
            details = call("animation_key_move", {"scene": scene, "player": "Player", "animation": "walk",
                                                  "keys": [{"track": 0, "time": 0}], "offset": 0.25, "save": True}, "not_editable")
            if details.get("reason") != "pinned":
                problems.append("pinned panel: move refused with reason " + str(details.get("reason")))
            if protocol_snapshot(workspace) != before or call("editor_history", {"scene": scene}) != history:
                problems.append("pinned panel: a refusal changed the files or the history")
            # The pinned player itself can still be edited.
            call("animation_key_insert", {"scene": scene, "player": "Other", "animation": "idle", "nodes": ["Sprite"],
                                          "property": "modulate", "time": 0.75, "reset": False, "save": False})
            call("rah_test_animation_pin", {"pinned": False})
            call("animation_key_insert", arguments)
        finally:
            # A failed run must not leave the panel pinned for the next section or the next call.
            try:
                call("rah_test_animation_pin", {"pinned": False})
            except DifferentialFailure:
                pass

    try:
        project = rah_reference.fresh_project(data, work / "project", case)
        differential_prepare(data, case, project)
        c = start_client(cfg, project, work / "data", "gate-differential-animation-guards",
                         env_overlay={"RAH_TEST_TOOLS": "1"}, test_tools=True)
        initialize(c)
        info = call("host_info")
        value = info.get("project", {}).get("path")
        if info.get("ready") is not True or not isinstance(value, str) or not Path(value).is_dir():
            raise DifferentialFailure("sandbox workspace unavailable")
        workspace = Path(value)
        original = protocol_snapshot(workspace)
        section("unsaved edits", unsaved_section)
        section("exact overlap move", exact_move_section)
        section("exact overlap insert", exact_insert_section)
        section("exact overlap bezier move", exact_bezier_move_section)
        section("external RESET", external_reset_section)
        section("pinned panel", pinned_section)
    except DifferentialFailure as error:
        problems.append(str(error))
    except Exception:  # Never print transport/OS exception values, which can contain paths.
        problems.append("animation guard suite execution failed")
    finally:
        if c is not None:
            try:
                if c.close() != 0:
                    problems.append("launcher shutdown failed")
                diagnostics = []
                for log in sorted((work / "data").glob("workspaces/*/*/logs/*")):
                    if log.is_file():
                        text = log.read_text(encoding="utf-8", errors="replace")
                        diagnostics.extend(rah_reference.diagnostic_lines(text))
                        if re.search(r"the sandbox (stopped responding|exited during startup)", text):
                            problems.append("sandbox crashed or restarted")
                diagnostics.extend(rah_reference.diagnostic_lines("\n".join(c.stderr)))
                if diagnostics:
                    problems.append("unexpected diagnostics: " + json.dumps(diagnostics)[:1200])
            except Exception:
                problems.append("shutdown or log inspection failed")
    return problems


def differential_art_guards(cfg: rah_build.Config, tmp: Path, data: dict) -> list[str]:
    """RAH-side checks of the sprite art and sprite sheet tools that the differential cases cannot make.

    The cases compare each call with the stock editor's dialogs, one call per fresh project; they cannot show that
    a call leaves nothing behind for the next one (the stock dialogs remember their spin boxes and their sheet), that
    unsaved edits survive, or that an undo returns every byte. This suite runs one sandbox on `tests/fixtures/art2d`
    and asserts:

    1. No dialog state leaks: a preview with the default settings is the same before and after calls that used other
       settings, and a sheet call after calls with an offset grid and another sheet takes its frame size from its own
       arguments, with regions equal to the ones the info tool lists for them.
    2. A scene with earlier unsaved edits keeps them in the file a sprite art call and a SpriteFrames call save.
    3. Every call is one undo step: undo returns the saved scene to the bytes it had before the call, redo to the bytes
       after it, undo again to the original. That includes the two-island sibling calls (the stock editor records one
       step per island, known issue E35) and the conversions. The history is as the decisions say: one "Create ...
       Sibling" action for the islands (D18), one "Add Animation" for a named add (D21), one "Add Frame" with no
       "Change Animation" for frames added to an animation that is not the node's current one, which stays current
       through the call, its undo and its redo (D22).
    4. An animation add undoes and redoes on its own node: with two AnimatedSprite2D nodes sharing frames, adding an
       animation to one, then editing the other, then undoing and redoing both, changes only the node the add named.
    5. A scene in a tab that is not the active one can be previewed and listed without crashing, switching tabs or
       recording history, and its own frames are editable (not read-only) there."""
    problems: list[str] = []
    work = tmp / "art-guards"
    c = None
    case = {"id": "art-guards", "fixture": "tests/fixtures/art2d", "scene": "", "arguments": {}}
    art = "res://art.tscn"

    def call(name, arguments=None, error=None):
        reply = c.request("tools/call", {"name": name, "arguments": arguments or {}},
                          timeout=900 if name == "host_info" else 180)
        if protocol_has_path(reply, name == "host_info"):
            raise DifferentialFailure("tool reply leaks path")
        result = reply.get("result", {})
        details = protocol_error_details(result)
        if error is not None:
            if "error" in reply or result.get("isError") is not True or details.get("code") != error:
                raise DifferentialFailure(name + ": expected " + error + ", got " + str(details.get("code")))
            return details
        if "error" in reply or result.get("isError") is True:
            raise DifferentialFailure(name + " call failed: " + str(details.get("code")) + " " + str(details.get("reason")))
        content = result.get("structuredContent")
        if not isinstance(content, dict):
            raise DifferentialFailure(name + " result unavailable")
        return content

    def scenes():
        return call("scene_list_open").get("scenes", [])

    def reset():
        call("transaction_revert", {"to": 0, "discard": True})
        for scene in scenes():
            if scene["path"]:
                call("scene_close", {"path": scene["path"], "discard": True})
        if protocol_snapshot(workspace) != original:
            problems.append("reverting the session did not restore the original bytes")

    def file_text(path):
        return (workspace / path.removeprefix("res://")).read_text(encoding="utf-8")

    def section(name, run):
        try:
            run()
        except DifferentialFailure as error:
            problems.append(name + ": " + str(error))
        try:
            reset()
        except DifferentialFailure as error:
            problems.append(name + " cleanup: " + str(error))

    def regions(result):
        return [item["region"] for item in result["added"]]

    def frames_info(node, scene=art):
        return call("sprite_frames_info", {"scene": scene, "node": node})

    def animation_of(node, scene=art):
        return frames_info(node, scene)["animation"]

    def animation_state(node, name, scene=art):
        """(frame count, speed) of a named animation of the node's frames, or None where there is none."""
        for item in frames_info(node, scene)["animations"]:
            if item["name"] == name:
                return item["frame_count"], item["fps"]
        return None

    def history_of(scene=art):
        return nodes_history_state(call("editor_history", {"scene": scene}))

    def current_tabs():
        return [s["path"] for s in scenes() if s["current"]]

    def leak_section():
        call("scene_open", {"path": art})
        preview = {"scene": art, "node": "Centered", "kind": "collision_polygon"}
        fresh = call("sprite_art_preview", preview)
        if (fresh["simplification"], fresh["shrink"], fresh["grow"]) != (2, 0, 2) or not fresh["valid"] or not fresh["polygons"]:
            problems.append("no leak: the default preview does not use the constructor settings")
        # Other settings on another sprite, and the same sprite traced with them: the settings must show.
        call("sprite_art_create_sibling", {"scene": art, "node": "Islands", "kind": "light_occluder",
                                           "simplification": 8.0, "shrink": 2, "grow": 0, "save": False})
        other = call("sprite_art_preview", {**preview, "simplification": 8.0, "shrink": 2, "grow": 0})
        if other["polygons"] == fresh["polygons"]:
            problems.append("no leak: the settings had no effect on the preview")
        again = call("sprite_art_preview", preview)
        if again != fresh:
            problems.append("no leak: the default preview changed after a call with other settings")
        # Sheets: an offset grid, another sheet, then the first sheet again without the offset.
        grid = {"scene": art, "node": "Walker", "animation": "walk", "save": False}
        offset_sheet = {"sheet": "res://sheet_offset.png", "h": 4, "v": 2}
        listing = call("sprite_frames_info", {"scene": art, "node": "Walker", "sheet": "res://sheet_offset.png", "h": 4, "v": 2,
                                              "offset": [4, 2], "separation": [2, 2]})
        expected = [item["region"] for item in listing["sheet"]["regions"]]
        first = call("sprite_frames_add_from_sheet", {**grid, **offset_sheet, "offset": [4, 2], "separation": [2, 2]})
        if regions(first) != expected:
            problems.append("no leak: the first sheet call's regions differ from the listed cells")
        listing = call("sprite_frames_info", {"scene": art, "node": "Walker", "sheet": "res://sheet.png", "h": 4, "v": 2})
        by_cell = {item["cell"]: item["region"] for item in listing["sheet"]["regions"]}
        second = call("sprite_frames_add_from_sheet", {**grid, "sheet": "res://sheet.png", "h": 4, "v": 2, "cells": [7, 0]})
        if regions(second) != [by_cell[7], by_cell[0]] or second["frame_size"] != [16, 16]:
            problems.append("no leak: a sheet call after an offset grid did not use its own grid")
        third = call("sprite_frames_add_from_sheet", {**grid, **offset_sheet, "cells": [0]})
        if third["frame_size"] != [17, 18] or regions(third) != [[0, 0, 17, 18]]:
            problems.append("no leak: a sheet call after an offset grid kept the offset or the separation")
        # Different animations in one session: the node's current animation is not changed by naming another.
        before = call("sprite_frames_info", {"scene": art, "node": "Walker"})
        call("sprite_frames_add_from_sheet", {**grid, "animation": "idle", "sheet": "res://sheet.png", "h": 4, "v": 2, "cells": [1]})
        after = call("sprite_frames_info", {"scene": art, "node": "Walker"})
        if before["animation"] != after["animation"]:
            problems.append("no leak: naming another animation changed the node's animation")

    def unsaved_section():
        call("scene_open", {"path": art})
        call("node_set_property", {"scene": art, "node": "Marker", "property": "z_index", "value": 7, "save": False})
        call("sprite_art_create_sibling", {"scene": art, "node": "Centered", "kind": "collision_polygon", "save": True})
        text = file_text(art)
        if "z_index = 7" not in text or 'type="CollisionPolygon2D"' not in text:
            problems.append("unsaved edits: the sprite art call did not save the earlier edit with its own")
        call("node_set_property", {"scene": art, "node": "Marker", "property": "z_index", "value": 8, "save": False})
        call("sprite_frames_animation_set", {"scene": art, "node": "Walker", "animation": "walk", "fps": 9, "save": True})
        text = file_text(art)
        if "z_index = 8" not in text or '"speed": 9.0' not in text:
            problems.append("unsaved edits: the SpriteFrames call did not save the earlier edit with its own")
        if [s["unsaved"] for s in scenes() if s["path"] == art] != [False]:
            problems.append("unsaved edits: the scene is still unsaved after the call")

    def exact(label, tool, arguments, names=None, check=None, actions=1):
        """One call, undone, redone and undone again, with the bytes, the history and an optional check at each stage.

        `names` are the exact action names the history must hold, in order (and then the count is theirs); the
        position must be on the last action after the call and the redo, and before the first after an undo.
        `check(stage)` is called after each of the four stages: "the call", "undo", "redo", "undo again"."""
        if names is not None:
            actions = len(names)
        call("scene_open", {"path": art})
        call("scene_save", {"path": art})
        untouched = file_text(art)
        call(tool, {"scene": art, "save": True, **arguments})
        after = file_text(art)
        if after == untouched:
            problems.append(label + ": the call changed nothing")

        def history(stage, position):
            recorded, current, _ = history_of()
            if len(recorded) != actions:
                problems.append(label + ": " + str(len(recorded)) + " undo step(s) recorded, expected " + str(actions))
            elif names is not None and recorded != names:
                problems.append(label + ": the history holds " + json.dumps(recorded) + ", expected " + json.dumps(names))
            elif current != position:
                problems.append(label + ": the history position after " + stage + " is " + str(current) + ", expected " + str(position))
            if check is not None:
                check(stage)

        history("the call", actions - 1)
        call("editor_undo", {"scene": art, "save": True})
        if file_text(art) != untouched:
            problems.append(label + ": one undo did not restore every byte")
        history("undo", -1)
        call("editor_redo", {"scene": art, "save": True})
        if file_text(art) != after:
            problems.append(label + ": redo did not restore the result")
        history("redo", actions - 1)
        call("editor_undo", {"scene": art, "save": True})
        if file_text(art) != untouched:
            problems.append(label + ": undo after redo did not restore every byte")
        history("undo again", -1)

    def undo_section():
        exact("two-island collision siblings", "sprite_art_create_sibling", {"node": "Islands", "kind": "collision_polygon"},
              names=["Create CollisionPolygon2D Sibling"])
        reset()
        exact("two-island occluder siblings", "sprite_art_create_sibling", {"node": "Islands", "kind": "light_occluder"},
              names=["Create LightOccluder2D Sibling"])
        reset()
        exact("polygon conversion of two islands", "sprite_art_convert", {"node": "Islands", "kind": "polygon_2d"})
        reset()
        exact("mesh conversion", "sprite_art_convert", {"node": "Centered", "kind": "mesh_2d"})
        reset()
        exact("sheet frames", "sprite_frames_add_from_sheet", {"node": "Walker", "animation": "walk", "sheet": "res://sheet.png", "h": 4, "v": 2, "order": "rl_bt"},
              names=["Add Frame"])
        reset()
        exact("speed", "sprite_frames_animation_set", {"node": "Walker", "animation": "walk", "fps": 24}, names=["Change Animation FPS"])
        reset()
        exact("loop", "sprite_frames_animation_set", {"node": "Walker", "animation": "walk", "loop": False}, names=["Change Animation Loop"])

    def other_animation_section():
        """D22: frames added to `idle` while `walk` is the node's animation: one "Add Frame" (the editor needs a
        Change Animation before it, which plays the other animation), and walk stays current through undo and redo."""
        counts = {"the call": 3, "undo": 1, "redo": 3, "undo again": 1}

        def stays(stage):
            if animation_of("Walker") != "walk":
                problems.append("frames into another animation: the node's animation changed at " + stage)
            state = animation_state("Walker", "idle")
            if state is None or state[0] != counts[stage]:
                problems.append("frames into another animation: idle holds " + str(state) + " frame(s) and speed at " + stage + ", expected " + str(counts[stage]) + " frames")
            walk = animation_state("Walker", "walk")
            if walk is None or walk[0] != 2:
                problems.append("frames into another animation: walk changed at " + stage)

        call("scene_open", {"path": art})
        stays_before = animation_state("Walker", "idle")
        if stays_before is None or stays_before[0] != 1 or animation_of("Walker") != "walk":
            problems.append("frames into another animation: the fixture is not as the check expects")
        exact("frames into another animation", "sprite_frames_add_from_sheet",
              {"node": "Walker", "animation": "idle", "sheet": "res://sheet.png", "h": 4, "v": 2, "cells": [2, 3]},
              names=["Add Frame"], check=stays)

    def animation_add_section():
        """D21: a named add is one "Add Animation" (the editor's is that and a rename); the node's current animation is
        recorded with it, so undo returns the node to the animation it had and redo to the new one."""
        expected = {"the call": "run", "undo": "walk", "redo": "run", "undo again": "walk"}

        def current(stage):
            if animation_of("Walker") != expected[stage]:
                problems.append("animation add: the node's animation at " + stage + " is " + animation_of("Walker") + ", expected " + expected[stage])
            exists = animation_state("Walker", "run") is not None
            if exists != (expected[stage] == "run"):
                problems.append("animation add: the animation " + ("is missing" if not exists else "was not removed") + " at " + stage)

        exact("animation add", "sprite_frames_animation_add", {"node": "Walker", "name": "run"}, names=["Add Animation"], check=current)

    def pair_section():
        """Undo and redo of an animation add change the node the add named and no other, in the order they were made."""
        pair = "res://art_pair.tscn"
        call("scene_open", {"path": pair})
        call("scene_save", {"path": pair})
        untouched = file_text(pair)

        def nodes(stage, a, b, jump, speed):
            if animation_of("A", pair) != a or animation_of("B", pair) != b:
                problems.append("two nodes: " + stage + " left A on " + animation_of("A", pair) + " and B on " + animation_of("B", pair) + ", expected " + a + " and " + b)
            if (animation_state("A", "jump", pair) is not None) != jump:
                problems.append("two nodes: the new animation " + ("is missing" if jump else "was not removed") + " at " + stage)
            walk = animation_state("B", "walk", pair)
            if walk is None or walk[1] != speed:
                problems.append("two nodes: B's walk speed at " + stage + " is " + str(walk) + ", expected " + str(speed))

        nodes("the start", "idle", "walk", False, 5.0)
        call("sprite_frames_animation_add", {"scene": pair, "node": "A", "name": "jump", "save": True})
        added = file_text(pair)
        nodes("the add on A", "jump", "walk", True, 5.0)
        # An edit of the other node, after the add: its history entry is above the add's.
        call("sprite_frames_animation_set", {"scene": pair, "node": "B", "animation": "walk", "fps": 12, "save": True})
        edited = file_text(pair)
        nodes("the edit on B", "jump", "walk", True, 12.0)
        for label, expected_bytes, state in (("the first undo", added, ("jump", "walk", True, 5.0)),
                                             ("the second undo", untouched, ("idle", "walk", False, 5.0))):
            call("editor_undo", {"scene": pair, "save": True})
            if file_text(pair) != expected_bytes:
                problems.append("two nodes: " + label + " did not restore every byte")
            nodes(label, *state)
        for label, expected_bytes, state in (("the first redo", added, ("jump", "walk", True, 5.0)),
                                             ("the second redo", edited, ("jump", "walk", True, 12.0))):
            call("editor_redo", {"scene": pair, "save": True})
            if file_text(pair) != expected_bytes:
                problems.append("two nodes: " + label + " did not restore the result")
            nodes(label, *state)
        recorded, position, _ = history_of(pair)
        if recorded != ["Add Animation", "Change Animation FPS"] or position != 1:
            problems.append("two nodes: the history holds " + json.dumps(recorded) + " at " + str(position))

    def inactive_tab_section():
        """A scene in a tab that is not the active one: previews and listings work (its sprites are not in the tree),
        refuse as for an active tab, and record nothing or switch tabs."""
        call("scene_open", {"path": art})
        call("scene_open", {"path": "res://art_root.tscn"})
        if current_tabs() != ["res://art_root.tscn"]:
            problems.append("inactive tab: the second scene did not become the active tab")
            return
        before = history_of(art)
        preview = call("sprite_art_preview", {"scene": art, "node": "Centered", "kind": "collision_polygon"})
        if not preview["valid"] or not preview["polygons"]:
            problems.append("inactive tab: the preview of a sprite of the other tab traced nothing")
        # The scene's own root is the sprite's scene, not the active tab's: a sprite the scene owns is convertible.
        again = call("sprite_art_preview", {"scene": art, "node": "Centered", "kind": "mesh_2d"})
        if not again["valid"] or again["vertex_count"] < 3:
            problems.append("inactive tab: the mesh preview of a sprite of the other tab traced nothing")
        # A sprite of a scene the scene instances is still foreign, as in an active tab, and an empty one is still empty.
        foreign = call("sprite_art_preview", {"scene": art, "node": "HolderEditable/Inner", "kind": "collision_polygon"}, "not_editable")
        if foreign.get("reason") != "foreign":
            problems.append("inactive tab: a sprite of an instanced scene was not refused as foreign")
        empty = call("sprite_art_preview", {"scene": art, "node": "Empty", "kind": "collision_polygon"}, "not_editable")
        if empty.get("reason") != "empty_texture":
            problems.append("inactive tab: a sprite with no texture was not refused as empty")
        info = frames_info("Walker")
        if info["in_scene"] is not True or info["read_only"] is not False:
            problems.append("inactive tab: the frames of the scene are reported in_scene " + str(info["in_scene"]) + ", read_only " + str(info["read_only"]))
        # Frames of another file are still judged as they are: not stored in this scene, and not imported.
        external = frames_info("External")
        if external["in_scene"] is not False or external["read_only"] is not False:
            problems.append("inactive tab: external frames are reported in_scene " + str(external["in_scene"]) + ", read_only " + str(external["read_only"]))
        if current_tabs() != ["res://art_root.tscn"] or history_of(art) != before:
            problems.append("inactive tab: a read switched the tab or recorded history")
        # Opening an instanced node's owner scene as the active tab must not make its frames look writable in art.tscn.
        call("scene_open", {"path": "res://animated_unit.tscn"})
        if current_tabs() != ["res://animated_unit.tscn"]:
            problems.append("inactive tab: the instanced owner scene did not become the active tab")
            return
        instanced = frames_info("InstancedFrames")
        if instanced["in_scene"] is not False or instanced["read_only"] is not True:
            problems.append("inactive tab: instanced frames with owner scene active are reported in_scene "
                            + str(instanced["in_scene"]) + ", read_only " + str(instanced["read_only"]))
        if current_tabs() != ["res://animated_unit.tscn"] or history_of(art) != before:
            problems.append("inactive tab: reading instanced frames switched the tab or recorded history")
        if sorted(s["path"] for s in scenes()) != sorted([art, "res://art_root.tscn", "res://animated_unit.tscn"]):
            problems.append("inactive tab: the open scenes changed")

    try:
        project = rah_reference.fresh_project(data, work / "project", case)
        differential_prepare(data, case, project)
        c = start_client(cfg, project, work / "data", "gate-differential-art-guards")
        initialize(c)
        info = call("host_info")
        value = info.get("project", {}).get("path")
        if info.get("ready") is not True or not isinstance(value, str) or not Path(value).is_dir():
            raise DifferentialFailure("sandbox workspace unavailable")
        workspace = Path(value)
        original = protocol_snapshot(workspace)
        section("dialog state", leak_section)
        section("unsaved edits", unsaved_section)
        section("exact undo", undo_section)
        section("frames into another animation", other_animation_section)
        section("animation add", animation_add_section)
        section("two nodes", pair_section)
        section("inactive tab", inactive_tab_section)
    except DifferentialFailure as error:
        problems.append(str(error))
    except Exception:  # Never print transport/OS exception values, which can contain paths.
        problems.append("art guard suite execution failed")
    finally:
        if c is not None:
            try:
                if c.close() != 0:
                    problems.append("launcher shutdown failed")
                diagnostics = []
                for log in sorted((work / "data").glob("workspaces/*/*/logs/*")):
                    if log.is_file():
                        text = log.read_text(encoding="utf-8", errors="replace")
                        diagnostics.extend(rah_reference.diagnostic_lines(text))
                        if re.search(r"the sandbox (stopped responding|exited during startup)", text):
                            problems.append("sandbox crashed or restarted")
                diagnostics.extend(rah_reference.diagnostic_lines("\n".join(c.stderr)))
                if diagnostics:
                    problems.append("unexpected diagnostics: " + json.dumps(diagnostics)[:1200])
            except Exception:
                problems.append("shutdown or log inspection failed")
    return problems


def differential_tile_guards(cfg: rah_build.Config, tmp: Path, data: dict) -> list[str]:
    """RAH-side checks of the TileSet and TileMapLayer tools that the differential cases cannot make.

    The cases compare each call with the stock editor, one call per fresh project; they cannot show that one call
    leaves nothing behind for the next, that unsaved edits survive, that undo and redo act on the TileSet or layer
    the call named, or that the tools are safe with the editor's other state. This suite runs one sandbox on
    `tests/fixtures/tiles` (and a second one for the one probe that makes the editor report errors of its own) and
    asserts:

    1. Headless opacity: the dummy renderer keeps texture images, so Auto-create finds the cells with an opaque
       pixel and only those (a cell at 5 percent alpha is below the editor's 0.1 threshold and is not a tile).
    2. Consecutive calls share nothing: a stroke gives the same cells after calls that used other tools, options,
       patterns and seeds; the same seed gives the same random cells on every run, and the next call without one is
       not affected by it.
    3. Unsaved edits survive: a call that does not save leaves its edit in the file a later call saves, for a scene
       and for a .tres TileSet.
    4. Undo and redo are exact and act on what the call named: strokes on two layers of one scene undo and redo one
       at a time in the order they were made, each changing its own layer only (checked with tilemap_cells and the
       saved bytes); the same for two scenes; a TileSet's inspector fields undo on the source each was set on, also
       after another source was edited (known issue E39, avoided). The two stock inexactnesses stay as they are:
       the alternative tile's next id (E38) and the tile order of a removed tile (E40).
    5. A field edit of a TileSet built into a scene is recorded in that scene's history (M6C-D30): the scene is
       unsaved, a close without discard is refused, undo and redo act on it, and a saved scene reopens with the value.
    6. A scene in a tab that is not the active one can be read (cells and TileSet) without crashing, switching tabs or
       recording history, a TileSet built into another scene is read-only, a deprecated TileMap is refused, and a
       layer under a hidden CanvasLayer or hidden parent reads as hidden and cannot be painted (M6C-D29).
    7. Limits: strokes beyond the cell limits, coordinates outside the int16 range (also the cells a brush covers
       beside the points) are refused with nothing changed: the layer's cells (with their values), the scene file and
       both histories are as they were, and the editor is idle after it; a bucket fill on a sparse layer is bounded.
       A stroke whose first batches are valid and whose last is not (the press and a motion stamp inside the range,
       the final stamp does not) leaves the scripted layer of `tile_hooks.tscn` exactly as it was, and its script's
       `_update_cells` is not run: the batches of an explicit stroke are applied to a copy of the layer, and the layer
       is written once, after the release has accepted every batch (M6C-D36). (The Terrains plugin
       shares that check for the neighbors its solver fixes beside the cells asked for. With this fixture's tiles the
       solver never rewrote a neighbor in any stroke tried, so no refusal of that kind can be provoked here; a stroke
       at the edge of the range writes only inside it.)
    8. A call made while a drag is open is refused before anything is retargeted: the drag, the selection, the
       edited layer, both histories and the active tab are as they were, and the drag still ends as one stroke.
    9. A seeded stroke leaves the editor's global random sequence alone (tilemap_paint and tilemap_paint_terrain).
    10. A save runs the internal update only of a layer that holds erased cells: erase, undo and redo save exactly,
        also in an editable instance, and a save never runs the update (a script's _update_cells) of a layer nobody
        erased from.
    11. Atlas commands on an unsaved atlas source are refused (the editor would record them in another history), and
        so is a transformed alternative id (M6C-D33): 4097, 8193 and 16385 are refused as `transformed_alternative` by
        `tileset_tiles_remove`, `tilemap_paint` and `tilemap_paint_terrain`, each leaving both histories, the scene and
        TileSet bytes, the layers' cells and the atlas alternatives as they were.
    12. Stranded tiles (second sandbox): a geometry edit that would leave tiles outside the texture is refused when it
        would be saved, nothing changed; unsaved, then removed with remove_outside and saved, the file loads in the
        stock editor without an error, and one undo brings the tiles back.

    13. Pattern previews at shutdown (RAH-X19): the last section of the main sandbox queues forty pattern previews and
        the sandbox is shut down at once. A headless sandbox draws no frame, so one preview's viewport is in the scene
        tree waiting for its frame and thirty-nine are still queued (not yet attached) when the shutdown starts; the
        editor must end them without a wait, exit with code 0 and print no warning. (The previews are made on the main
        thread, so no shutdown can start in the middle of a readback, which is one deferred call.)

    Each sandbox is shut down with its stdin closed; the launcher reports the editor's own exit code and it must be 0."""
    problems: list[str] = []
    root = tmp / "tile-guards"
    case = {"id": "tile-guards", "fixture": "tests/fixtures/tiles", "scene": "", "arguments": {}}
    main = "res://tiles.tscn"
    second = "res://tiles_second.tscn"
    layers = "res://tiles_layers.tscn"
    hooks = "res://tile_hooks.tscn"
    ground = "res://ground.tres"
    palette = [{"source": 0, "atlas_coords": [0, 0]}]
    trio = [{"source": 0, "atlas_coords": [0, 0]}, {"source": 0, "atlas_coords": [1, 0]}, {"source": 0, "atlas_coords": [2, 0]}]
    st: dict = {"c": None, "workspace": None, "original": None}

    def call(name, arguments=None, error=None):
        reply = st["c"].request("tools/call", {"name": name, "arguments": arguments or {}},
                                timeout=900 if name == "host_info" else 180)
        if protocol_has_path(reply, name == "host_info"):
            raise DifferentialFailure("tool reply leaks path")
        result = reply.get("result", {})
        details = protocol_error_details(result)
        if error is not None:
            if "error" in reply or result.get("isError") is not True or details.get("code") != error:
                raise DifferentialFailure(name + ": expected " + error + ", got " + str(details.get("code")))
            return details
        if "error" in reply or result.get("isError") is True:
            raise DifferentialFailure(name + " call failed: " + str(details.get("code")) + " " + str(details.get("reason")))
        content = result.get("structuredContent")
        if not isinstance(content, dict):
            raise DifferentialFailure(name + " result unavailable")
        return content

    def scenes():
        return call("scene_list_open").get("scenes", [])

    def reset():
        call("transaction_revert", {"to": 0, "discard": True})
        for scene in scenes():
            if scene["path"]:
                call("scene_close", {"path": scene["path"], "discard": True})
        if protocol_snapshot(st["workspace"]) != st["original"]:
            problems.append("reverting the session did not restore the original bytes")

    def file_text(path):
        return (st["workspace"] / path.removeprefix("res://")).read_text(encoding="utf-8")

    def file_bytes(path):
        return (st["workspace"] / path.removeprefix("res://")).read_bytes()

    def section(name, run, reset_after=True):
        try:
            run()
        except DifferentialFailure as error:
            problems.append(name + ": " + str(error))
        if not reset_after:
            return  # The shutdown that ends the sandbox is the next thing to happen (see the previews section).
        try:
            reset()
        except DifferentialFailure as error:
            problems.append(name + " cleanup: " + str(error))

    def cells(scene, node):
        listing = call("tilemap_cells", {"scene": scene, "node": node, "limit": 5000})
        return {tuple(item["cell"]): (item["source"], tuple(item["atlas_coords"]), item["alternative"]) for item in listing["cells"]}

    def tiles_of(source, path=ground):
        return [tuple(t["atlas_coords"]) for t in call("tileset_info", {"path": path, "source": source, "limit": 1000})["tiles"]]

    def sources():
        return {s["id"]: s for s in call("tileset_info", {"path": ground})["sources"]}

    def history_of(scene=main):
        state = call("editor_history", {"scene": scene})
        return nodes_history_state(state), nodes_history_state(state["global"])

    def current_tabs():
        return [s["path"] for s in scenes() if s["current"]]

    def delta(before, after):
        """The first lines that differ between two files, for a message (res:// text only)."""
        a, b = before.splitlines(), after.splitlines()
        return json.dumps([l for l in a if l not in b][:3] + ["->"] + [l for l in b if l not in a][:3])[:300]

    def undo(scene=main, resource=None, save=True):
        call("editor_undo", {"scene": scene, "save": save, **({"resource": resource} if resource else {})})

    def redo(scene=main, resource=None, save=True):
        call("editor_redo", {"scene": scene, "save": save, **({"resource": resource} if resource else {})})

    def paint(node, tool, points, scene=main, **extra):
        return call("tilemap_paint", {"scene": scene, "node": node, "tool": tool, "points": points, "save": True, **extra})

    def probe(action, **extra):
        return call("rah_test_tiles", {"action": action, **extra})

    def saved_tile_set():
        """The TileSet file as the editor serializes it with nothing changed: an edit and its undo, saved."""
        call("tileset_atlas_set_property", {"path": ground, "source": 1, "property": "name", "value": "Normalizing", "save": True})
        undo(resource=ground)
        return file_text(ground)

    def updates():
        """The count of the scripted layer's _update_cells calls, once it has stopped changing."""
        seen = None
        for _ in range(40):
            value = call("node_get_property", {"scene": hooks, "node": "Hooked", "property": "update_calls"})["value"]
            if value == seen:
                return value
            seen = value
            time.sleep(0.25)
        raise DifferentialFailure("the scripted layer keeps updating")

    def alternatives_of(source):
        return sorted((tuple(t["atlas_coords"]), tuple(t.get("alternatives", ()))) for t in call("tileset_info", {"path": ground, "source": source, "limit": 1000})["tiles"])

    def idle_state():
        state = probe("state")
        if state["tiles_dragging"] or state["terrains_dragging"] or state["atlas_dragging"]:
            raise DifferentialFailure("an editor drag is open: " + json.dumps(state))
        return state

    # --- Sections of the main sandbox -------------------------------------------------------

    def opacity_section():
        created = call("tileset_tiles_auto", {"path": ground, "source": 0, "mode": "create_opaque", "save": True})
        if sorted(map(tuple, created["created"])) != [(0, 1), (2, 1), (3, 0)]:
            problems.append("opacity: create_opaque made " + json.dumps(created["created"]) + ", expected the cells with an opaque pixel: (3, 0), (0, 1), (2, 1)")
        removed = call("tileset_tiles_auto", {"path": ground, "source": 0, "mode": "remove_transparent", "save": True})
        if [tuple(t) for t in removed["removed"]] != [(3, 1)]:
            problems.append("opacity: remove_transparent removed " + json.dumps(removed["removed"]) + ", expected only the clear cell (3, 1)")
        if (1, 1) in tiles_of(0):
            problems.append("opacity: the cell at 5 percent alpha became a tile")

    def isolation_section():
        call("scene_open", {"path": main})
        first = paint("Empty", "paint", [[2, 2]], tiles=palette, save=False)
        undo(save=False)
        # Other tools, options, a pattern with a transform, a seeded random fill and a terrain stroke.
        paint("Ground", "bucket", [[2, 1]], tiles=palette, save=False)
        paint("Empty", "rect", [[0, 0], [5, 3]], tiles=trio[:2], random=True, scattering=2, seed=9, save=False)
        paint("Half", "paint", [[1, 1]], pattern=0, transform=["flip_h"], save=False)
        call("tilemap_paint_terrain", {"scene": main, "node": "Terrain", "tool": "line", "points": [[0, 3], [3, 3]], "terrain_set": 0, "terrain": 0, "save": False})
        for _ in range(4):
            undo(save=False)
        again = paint("Empty", "paint", [[2, 2]], tiles=palette, save=False)
        if first["cells"] != again["cells"] or first["touched"] != again["touched"]:
            problems.append("consecutive calls: the same stroke gave " + json.dumps(again["cells"]) + " after other calls, not " + json.dumps(first["cells"]))
        undo(save=False)
        randoms = []
        for _ in range(2):
            result = paint("Empty", "rect", [[0, 0], [5, 3]], tiles=trio, random=True, scattering=0.5, seed=21, save=False)
            randoms.append(json.dumps(result["cells"], sort_keys=True))
            undo(save=False)
        if randoms[0] != randoms[1]:
            problems.append("consecutive calls: the same seed gave different cells")
        plain = paint("Empty", "rect", [[0, 0], [3, 2]], tiles=palette, save=False)
        wanted = {"source": 0, "atlas_coords": [0, 0], "alternative": 0}
        if plain["changed"] != 12 or any(item["after"] != wanted for item in plain["cells"]):
            problems.append("consecutive calls: a plain stroke after random calls placed another tile or left cells empty")

    def unsaved_section():
        call("scene_open", {"path": main})
        paint("Empty", "paint", [[0, 0], [2, 0]], tiles=palette, save=False)
        paint("Built", "paint", [[5, 5]], tiles=palette, save=True)
        call("scene_close", {"path": main, "discard": True})
        call("scene_open", {"path": main})
        if len(cells(main, "Empty")) != 3 or (5, 5) not in cells(main, "Built"):
            problems.append("unsaved edits: the saved scene lost the earlier unsaved stroke or the later one")
        call("tileset_tiles_create", {"path": ground, "source": 0, "tiles": [{"atlas_coords": [1, 1]}], "save": False})
        call("tileset_atlas_set_property", {"path": ground, "source": 1, "property": "name", "value": "Saved later", "save": True})
        if (1, 1) not in tiles_of(0) or "Saved later" not in file_text(ground) or "1:1/0 = 0" not in file_text(ground):
            problems.append("unsaved edits: the TileSet file lost the earlier unsaved tile")

    def undo_section():
        call("scene_open", {"path": main})
        # The editor's serialization of the untouched scene (it gives the TileSets a uid reference once they are loaded).
        paint("Empty", "paint", [[50, 50]], tiles=palette)
        undo()
        base = file_text(main)
        first_before = cells(main, "Empty")
        built_before = cells(main, "Built")
        paint("Empty", "paint", [[0, 0], [3, 0]], tiles=palette)
        after_first = file_text(main)
        paint("Built", "rect", [[0, 0], [1, 1]], tiles=palette)
        after_second = file_text(main)
        if history_of()[0][0] != ["Paint tiles", "Paint tiles"]:
            problems.append("undo: the history is " + json.dumps(history_of()[0][0]))
        undo()
        if file_text(main) != after_first or cells(main, "Built") != built_before or cells(main, "Empty") == first_before:
            problems.append("undo: the first undo did not remove the second layer's stroke only")
        undo()
        if file_text(main) != base or cells(main, "Empty") != first_before:
            problems.append("undo: the second undo did not restore every byte: " + delta(base, file_text(main)))
        redo()
        redo()
        if file_text(main) != after_second:
            problems.append("undo: redo did not restore the result")
        undo()
        undo()
        call("tilemap_paint_terrain", {"scene": main, "node": "Terrain", "tool": "rect", "points": [[0, 2], [3, 4]], "terrain_set": 0, "terrain": 0, "save": True})
        undo()
        if file_text(main) != base:
            problems.append("undo: a terrain stroke's undo did not restore every byte: " + delta(base, file_text(main)))
        # Two scenes: each scene's history is its own.
        call("scene_open", {"path": second})
        paint("Layer", "paint", [[3, 3]], scene=second, tiles=palette)
        paint("Empty", "paint", [[7, 7]], scene=main, tiles=palette)
        second_after = file_text(second)
        undo(scene=second)
        if (7, 7) not in cells(main, "Empty") or (3, 3) in cells(second, "Layer"):
            problems.append("undo: undoing in one scene touched the other scene or missed its own")
        redo(scene=second)
        if file_text(second) != second_after or (7, 7) not in cells(main, "Empty"):
            problems.append("undo: redo in one scene did not restore it exactly")

    def tile_set_undo_section():
        call("scene_open", {"path": main})
        call("tileset_atlas_set_property", {"path": ground, "source": 3, "property": "margins", "value": [0, 0], "save": True})
        call("tileset_atlas_set_property", {"path": ground, "source": 1, "property": "name", "value": "Other", "save": True})
        undo(resource=ground)
        undo(resource=ground)
        listed = sources()
        if listed[3]["margins"] != [2, 2] or listed[1]["name"] != "":
            problems.append("tile set undo: an inspector field's undo set the value on the wrong source: " + json.dumps([listed[3]["margins"], listed[1]["name"]]))
        redo(resource=ground)
        redo(resource=ground)
        listed = sources()
        if listed[3]["margins"] != [0, 0] or listed[1]["name"] != "Other":
            problems.append("tile set undo: redo of the inspector fields did not set both")
        call("transaction_revert", {"to": 0, "discard": True})
        base = saved_tile_set()
        call("tileset_tiles_create", {"path": ground, "source": 0, "tiles": [{"atlas_coords": [0, 1], "size": [2, 1]}], "save": True})
        undo(resource=ground)
        if file_text(ground) != base:
            problems.append("tile set undo: undoing a created tile did not restore every byte")
        call("tileset_tiles_auto", {"path": ground, "source": 0, "mode": "create_opaque", "save": True})
        undo(resource=ground)
        if file_text(ground) != base:
            problems.append("tile set undo: undoing auto-create did not restore every byte")
        call("tileset_alternative_create", {"path": ground, "source": 0, "atlas_coords": [0, 0], "save": True})
        undo(resource=ground)
        left = [line for line in file_text(ground).splitlines() if line not in base.splitlines()]
        if left != ["0:0/next_alternative_id = 2"]:
            problems.append("tile set undo: the alternative create's undo left " + json.dumps(left) + " (E38: only the next id)")
        call("transaction_revert", {"to": 0, "discard": True})
        base = saved_tile_set()
        call("tileset_tiles_remove", {"path": ground, "source": 0, "tiles": [{"atlas_coords": [0, 0]}, {"atlas_coords": [1, 0]}], "save": True})
        removed_text = file_text(ground)
        undo(resource=ground)
        if sorted(file_text(ground).splitlines()) != sorted(base.splitlines()):
            problems.append("tile set undo: undoing a tile removal did not restore every line (E40 allows only another tile order)")
        redo(resource=ground)
        if file_text(ground) != removed_text:
            problems.append("tile set undo: redo of a tile removal did not restore the result")

    def built_in_field_section():
        call("scene_open", {"path": main})
        sub = {"path": main, "sub_resource": "TileSet_7osof", "source": 0}

        def name():
            return call("tileset_info", {"path": main, "sub_resource": "TileSet_7osof"})["sources"][0]["name"]

        before = history_of()
        original_name = name()
        result = call("tileset_atlas_set_property", {**sub, "property": "name", "value": "Edited built-in", "save": False})
        if result["history"] != "scene" or name() != "Edited built-in":
            problems.append("built-in field: the edit was reported as " + json.dumps(result["history"]) + " or not applied")
        after = history_of()
        if after[0][0] != before[0][0] + ["Set name"] or after[1] != before[1]:
            problems.append("built-in field: the edit is not one action of the scene's history alone: " + json.dumps([after, before]))
        if [s["unsaved"] for s in scenes() if s["path"] == main] != [True]:
            problems.append("built-in field: the scene is not marked unsaved")
        call("scene_close", {"path": main}, "unsaved")
        if current_tabs() != [main] or name() != "Edited built-in":
            problems.append("built-in field: a refused close changed the tab or the edit")
        undo(save=False)
        if name() != original_name or history_of()[1] != before[1]:
            problems.append("built-in field: undo did not restore the name, or touched the global history")
        redo(save=False)
        if name() != "Edited built-in":
            problems.append("built-in field: redo did not set the name")
        call("scene_save", {"path": main})
        call("scene_close", {"path": main})
        call("scene_open", {"path": main})
        if name() != "Edited built-in" or "Edited built-in" not in file_text(main):
            problems.append("built-in field: the saved scene did not reopen with the name")

    def inactive_tab_section():
        call("scene_open", {"path": main})
        call("scene_open", {"path": second})
        if current_tabs() != [second]:
            problems.append("inactive tab: the second scene did not become the active tab")
            return
        before = history_of(main)
        listing = call("tilemap_cells", {"scene": main, "node": "Ground"})
        if listing["total"] != 6 or listing["enabled"] is not True or listing["visible"] is not True:
            problems.append("inactive tab: the cells of the other tab were " + json.dumps({k: listing[k] for k in ("total", "enabled", "visible")}))
        if call("tilemap_cells", {"scene": main, "node": "Hidden"})["visible"] is not False:
            problems.append("inactive tab: a hidden layer is reported visible")
        if call("tilemap_cells", {"scene": main, "node": "Disabled"})["enabled"] is not False:
            problems.append("inactive tab: a disabled layer is reported enabled")
        call("tilemap_cells", {"scene": main, "node": "Legacy"}, "unsupported")
        info = call("tileset_info", {"path": main, "sub_resource": "TileSet_7osof"})
        if info["in_scene"] is not True or info["read_only"] is not False or info["history"] != "scene" or info["open"] is not True:
            problems.append("inactive tab: the built-in TileSet is " + json.dumps({k: info[k] for k in ("in_scene", "read_only", "history", "open")}))
        file_info = call("tileset_info", {"path": ground})
        if file_info["in_scene"] is not False or file_info["history"] != "global" or file_info["read_only"] is not False:
            problems.append("inactive tab: a .tres TileSet is not reported global and writable")
        if current_tabs() != [second] or history_of(main) != before:
            problems.append("inactive tab: a read switched the tab or recorded history")
        # A layer of an instanced scene has that scene's TileSet: read-only for the scene that instances it, and here
        # with the owner scene as the active tab too.
        foreign = call("tilemap_cells", {"scene": main, "node": "HolderEditable/Inner"})["tile_set"]
        own = call("tilemap_cells", {"scene": main, "node": "Built"})["tile_set"]
        if foreign["read_only"] is not True or foreign["in_scene"] is not False or own["read_only"] is not False or own["in_scene"] is not True:
            problems.append("inactive tab: the TileSets of an instanced layer and of a built-in layer are " + json.dumps([foreign, own]))
        call("scene_open", {"path": "res://tile_unit.tscn"})
        if current_tabs() != ["res://tile_unit.tscn"]:
            problems.append("inactive tab: the owner scene did not become the active tab")
            return
        foreign = call("tilemap_cells", {"scene": main, "node": "HolderEditable/Inner"})["tile_set"]
        if foreign["read_only"] is not True or foreign["in_scene"] is not False:
            problems.append("inactive tab: with the owner scene active, the instanced layer's TileSet is " + json.dumps(foreign))
        if current_tabs() != ["res://tile_unit.tscn"] or history_of(main) != before:
            problems.append("inactive tab: reading with the owner scene active switched the tab or recorded history")

    def hidden_layer_section():
        # A hidden CanvasLayer or a hidden parent hides what is under it, in a tab that is not active (the visibility is
        # rebuilt from the engine's rules) and in the active one (the engine's own answer).
        expected = {"Overlay/Under": False, "HiddenParent/Inner": False, "Shown": True}
        call("scene_open", {"path": layers})
        call("scene_open", {"path": main})
        for phase in ("inactive", "active"):
            for node, visible in expected.items():
                found = call("tilemap_cells", {"scene": layers, "node": node})["visible"]
                if found is not visible:
                    problems.append("hidden layers: " + node + " reads visible=" + json.dumps(found) + " with its scene " + phase)
            if phase == "inactive":
                call("scene_open", {"path": layers})
        for node in ("Overlay/Under", "HiddenParent/Inner"):
            details = call("tilemap_paint", {"scene": layers, "node": node, "tool": "paint", "points": [[1, 1]], "tiles": palette, "save": True}, "not_editable")
            if details.get("reason") != "layer_hidden":
                problems.append("hidden layers: painting " + node + " was refused as " + str(details.get("reason")))
        if cells(layers, "Overlay/Under") != {(0, 0): (0, (0, 0), 0)} or history_of(layers)[0] != ([], -1, False):
            problems.append("hidden layers: a refused paint changed the layer or its history")

    def limits_section():
        call("scene_open", {"path": main})
        before = (history_of(), cells(main, "Empty"), cells(main, "Terrain"), file_bytes(main))
        corner = {"scene": main, "node": "Empty", "tool": "rect", "points": [[-32768, -32768], [32767, 32767]], "save": True}
        refusals = (
            ("a rect across the plane", "tilemap_paint", {**corner, "tiles": palette}, "too_many_cells"),
            ("an erase across the plane", "tilemap_paint", {**corner, "erase": True}, "too_many_cells"),
            ("a line across the plane with a pattern", "tilemap_paint", {"scene": main, "node": "Empty", "tool": "line", "points": [[-32768, 0], [32767, 0]], "pattern": 1, "save": True}, "too_many_cells"),
            ("a cell beyond int16", "tilemap_paint", {"scene": main, "node": "Empty", "tool": "paint", "points": [[32768, 0]], "tiles": palette, "save": True}, "cell_out_of_range"),
            ("a cell at 1e30", "tilemap_paint", {"scene": main, "node": "Empty", "tool": "paint", "points": [[0, 1e30]], "tiles": palette, "save": True}, "cell_out_of_range"),
            ("a bucket fill of the sparse layer", "tilemap_paint", {"scene": main, "node": "Sparse", "tool": "bucket", "points": [[5, 5]], "tiles": palette, "save": True}, "too_many_cells"),
            ("a terrain rect over 4096 cells", "tilemap_paint_terrain", {"scene": main, "node": "Terrain", "tool": "rect", "points": [[0, 0], [64, 64]], "terrain_set": 0, "terrain": 0, "save": True}, "too_many_cells"),
            ("random with the eraser", "tilemap_paint", {"scene": main, "node": "Empty", "tool": "paint", "points": [[0, 0]], "erase": True, "random": True, "save": True}, "erase_random"),
            ("a rotation of a pattern on a half-offset grid", "tilemap_paint", {"scene": main, "node": "Half", "tool": "paint", "points": [[0, 0]], "pattern": 0, "transform": ["rotate_left"], "save": True}, "transform_unavailable"),
            # The point is inside the range; the cells the brush covers beside it are not.
            ("a brush stamped past the edge (paint)", "tilemap_paint", {"scene": main, "node": "Empty", "tool": "paint", "points": [[32767, 0]], "tiles": trio, "save": True}, "cell_out_of_range"),
            ("a brush stamped past the edge (line)", "tilemap_paint", {"scene": main, "node": "Empty", "tool": "line", "points": [[32760, 0], [32767, 0]], "tiles": trio, "save": True}, "cell_out_of_range"),
            ("a pattern stamped past the edge (paint, corner)", "tilemap_paint", {"scene": main, "node": "Empty", "tool": "paint", "points": [[32767, 32767]], "pattern": 1, "save": True}, "cell_out_of_range"),
            ("a pattern stamped past the edge (paint, right edge)", "tilemap_paint", {"scene": main, "node": "Empty", "tool": "paint", "points": [[32767, 0]], "pattern": 1, "save": True}, "cell_out_of_range"),
            ("a pattern stamped past the edge (paint, bottom edge)", "tilemap_paint", {"scene": main, "node": "Empty", "tool": "paint", "points": [[0, 32767]], "pattern": 1, "save": True}, "cell_out_of_range"))
        for label, tool, arguments, reason in refusals:
            details = call(tool, arguments, "bad_argument")
            if details.get("reason") != reason:
                problems.append("limits: " + label + " was refused as " + str(details.get("reason")) + ", expected " + reason)
            after = (history_of(), cells(main, "Empty"), cells(main, "Terrain"), file_bytes(main))
            if after != before:
                problems.append("limits: " + label + " recorded history, changed cells or changed the scene file")
            idle_state()
        # At the edge of the range the solver writes only cells inside it: nothing is written outside, nothing wraps.
        edge = call("tilemap_paint_terrain", {"scene": main, "node": "Terrain", "tool": "paint", "points": [[32767, 0]], "terrain_set": 0, "terrain": 0, "save": False})
        if any(not (-32768 <= v <= 32767) for item in edge["cells"] for v in item["cell"]) or [item["cell"] for item in edge["cells"]] != [[32767, 0]]:
            problems.append("limits: a terrain stroke at the edge of the range wrote " + json.dumps(edge["cells"])[:200])
        undo(save=False)
        # The editor is not wedged by a refusal: the next stroke works, as one action.
        result = paint("Empty", "rect", [[0, 0], [99, 99]], tiles=palette, save=False)
        if result["changed"] != 10000 or len(result["cells"]) != 256 or result["truncated"] is not True:
            problems.append("limits: a 100 x 100 rect reported " + str(result["changed"]) + " changed cells, " + str(len(result["cells"])) + " listed")
        undo(save=False)
        if cells(main, "Empty"):
            problems.append("limits: one undo did not remove the whole rect")

    def refused_stroke_section():
        # The batches of an explicit stroke are applied to a copy of the layer; the layer is written once, after the release
        # accepted every batch. A stroke whose first batches are inside the range and whose last is not must leave the
        # layer as it was: the cells (with their values), the scene's bytes, both histories, and the layer's script
        # (a scripted layer's _update_cells runs for every cell that is made dirty, even when the value is put back).
        call("scene_open", {"path": hooks})
        pair = trio[:2]
        # Selecting a layer lets the editor refresh the others, so the layer is selected by a stroke and its undo first.
        paint("Hooked", "paint", [[7, 7]], scene=hooks, tiles=pair)
        undo(scene=hooks)
        count = updates()
        before = (history_of(hooks), cells(hooks, "Hooked"), file_bytes(hooks), count)
        # Each point is where the two-cell brush's left cell lands, and a paint stroke stamps the brush on the grid its first
        # stamp makes (every second cell here): the stroke begun at 32761 stamps at 32761, 32763, 32765 and 32767, the last of
        # which reaches 32768.
        refusals = (
            ("a press and a motion inside the range, then a stamp past the edge", {"tool": "paint", "points": [[32761, 0], [32765, 0], [32767, 0]]}),
            ("a press inside the range, then a stamp past the edge", {"tool": "paint", "points": [[32765, 0], [32767, 0]]}),
            ("a stamp past the edge in the press", {"tool": "paint", "points": [[32767, 0]]}),
            ("a line whose end stamp is past the edge", {"tool": "line", "points": [[32761, 0], [32767, 0]]}))
        for label, arguments in refusals:
            try:
                details = call("tilemap_paint", {"scene": hooks, "node": "Hooked", "tiles": pair, "save": True, **arguments}, "bad_argument")
            except DifferentialFailure as error:
                raise DifferentialFailure(label + ": " + str(error))
            if details.get("reason") != "cell_out_of_range":
                problems.append("refused strokes: " + label + " was refused as " + str(details.get("reason")) + ", expected cell_out_of_range")
            after = (history_of(hooks), cells(hooks, "Hooked"), file_bytes(hooks), updates())
            if after != before:
                problems.append("refused strokes: " + label + " changed the layer's cells, the scene file, a history or the script's update count (" + str(before[3]) + " -> " + str(after[3]) + ")")
            idle_state()
        # The count moves when a stroke is accepted, so the checks above can fail.
        paint("Hooked", "paint", [[3, 3], [5, 3]], scene=hooks, tiles=pair)
        if updates() <= count:
            problems.append("refused strokes: an accepted stroke did not run the scripted layer's update, so the checks above prove nothing")

    def busy_section():
        call("scene_open", {"path": main})
        call("scene_open", {"path": second})
        call("scene_open", {"path": main})
        for terrain in (False, True):
            label = "busy (" + ("terrain" if terrain else "tiles") + "): "
            expected_layer = "Terrain" if terrain else "Empty"
            probe("drag_begin", scene=main, node=expected_layer, tool="paint", points=[[0, 0], [2, 0]], tiles=palette, terrain=terrain)
            opened = probe("state")
            if not opened["terrains_dragging" if terrain else "tiles_dragging"] or opened["selection"] != [expected_layer] or opened["edited_layer"] != expected_layer:
                problems.append(label + "the open drag is " + json.dumps(opened))
            before = (history_of(), current_tabs(), cells(main, "Ground"))
            attempts = (
                ("tilemap_paint", {"scene": main, "node": "Ground", "tool": "paint", "points": [[9, 9]], "tiles": palette, "save": True}),
                ("tilemap_paint", {"scene": second, "node": "Layer", "tool": "paint", "points": [[9, 9]], "tiles": palette, "save": True}),
                ("tilemap_paint_terrain", {"scene": main, "node": "Terrain", "tool": "paint", "points": [[9, 9]], "terrain_set": 0, "terrain": 0, "save": True}),
                ("tileset_tiles_create", {"path": ground, "source": 0, "tiles": [{"atlas_coords": [1, 1]}], "save": True}),
                ("tileset_atlas_add", {"path": ground, "texture": "res://blank.png", "save": True}),
                ("tileset_atlas_set_property", {"path": main, "sub_resource": "TileSet_7osof", "source": 0, "property": "name", "value": "Busy", "save": True}))
            for name, arguments in attempts:
                call(name, arguments, "busy")
                state = probe("state")
                if state != opened or (history_of(), current_tabs(), cells(main, "Ground")) != before:
                    problems.append(label + name + " changed the drag, the selection, a history, the tab or a layer: " + json.dumps(state))
            probe("drag_end")
            idle_state()
            actions = history_of()[0][0]
            if actions != ["Paint terrain" if terrain else "Paint tiles"]:
                problems.append(label + "the open drag did not end as one stroke: " + json.dumps(actions))
            if len(cells(main, expected_layer)) < 3:
                problems.append(label + "the open drag's cells are not in the layer")
            reset()
            call("scene_open", {"path": main})

    def random_stream_section():
        call("scene_open", {"path": main})
        probe("random_seed", seed=4242)
        expected = probe("random_draw")["value"]
        tile_stroke = {"scene": main, "node": "Empty", "tool": "rect", "points": [[0, 0], [5, 3]], "tiles": trio, "random": True, "scattering": 0.5, "seed": 7, "save": False}
        terrain_stroke = {"scene": main, "node": "Empty", "tool": "rect", "points": [[0, 0], [3, 3]], "terrain_set": 0, "terrain": 1, "seed": 3, "save": False}
        for label, tool, arguments in (("tiles", "tilemap_paint", tile_stroke), ("terrain", "tilemap_paint_terrain", terrain_stroke)):
            probe("random_seed", seed=4242)
            first = call(tool, arguments)
            drawn = probe("random_draw")["value"]
            undo(save=False)
            if drawn != expected:
                problems.append("random stream: a seeded " + label + " stroke changed the editor's global random sequence (next value " + str(drawn) + ", expected " + str(expected) + ")")
            probe("random_seed", seed=99)
            repeated = call(tool, arguments)
            undo(save=False)
            if repeated["cells"] != first["cells"]:
                problems.append("random stream: a seeded " + label + " stroke depends on the global random sequence")

    def erased_cells_section():
        call("scene_open", {"path": main})
        paint("Empty", "paint", [[50, 50]], tiles=palette)
        undo()
        base = file_text(main)
        paint("Empty", "paint", [[0, 0], [3, 0]], tiles=palette)
        paint("Empty", "paint", [[0, 0], [3, 0]], erase=True)
        if file_text(main) != base:
            problems.append("erased cells: an erase stroke saved as another file than the untouched layer: " + delta(base, file_text(main)))
        undo()
        undo()
        if file_text(main) != base:
            problems.append("erased cells: undoing a stroke and an erase did not restore every byte: " + delta(base, file_text(main)))
        redo()
        redo()
        if file_text(main) != base:
            problems.append("erased cells: redoing a stroke and an erase did not restore every byte: " + delta(base, file_text(main)))
        undo()
        undo()
        paint("HolderEditable/Inner", "paint", [[4, 4]], tiles=palette)
        undo()
        if file_text(main) != base:
            problems.append("erased cells: undoing a stroke in an editable instance did not restore every byte: " + delta(base, file_text(main)))
        # A script's _update_cells runs for a layer that is changed, not for one that is only in a scene that is saved.
        call("scene_open", {"path": hooks})

        if updates() < 1:
            problems.append("erased cells: the scripted layer was never updated, so the check below proves nothing")
        # Selecting a layer lets the editor refresh the others (its own highlight), so the count is taken after one stroke
        # has selected the layer; from there on only saves run: an erase, undos and redos.
        paint("Plain", "paint", [[3, 3]], scene=hooks, tiles=palette)
        count = updates()
        paint("Plain", "paint", [[3, 3], [5, 3]], scene=hooks, tiles=palette)
        paint("Plain", "paint", [[3, 3], [5, 3]], scene=hooks, erase=True)
        undo(scene=hooks)
        undo(scene=hooks)
        redo(scene=hooks)
        redo(scene=hooks)
        if updates() != count:
            problems.append("erased cells: saving a scene ran the update of a scripted layer nobody erased from")
        paint("Hooked", "paint", [[0, 0]], scene=hooks, erase=True)
        if updates() <= count:
            problems.append("erased cells: the layer that was erased from was not updated")

    def atlas_section():
        call("scene_open", {"path": main})
        added = call("tileset_atlas_add", {"path": ground, "texture": "res://blank.png", "save": False})
        call("tileset_tiles_auto", {"path": ground, "source": added["source"], "mode": "create_opaque", "save": False}, "not_editable")
        saved = call("tileset_atlas_add", {"path": ground, "texture": "res://extra.png", "save": True})
        auto = call("tileset_tiles_auto", {"path": ground, "source": saved["source"], "mode": "create_opaque", "save": True})
        if sorted(map(tuple, auto["created"])) != [(0, 0), (1, 0), (2, 0)]:
            problems.append("atlas: auto-create on the new atlas made " + json.dumps(auto["created"]))
        # A transformed alternative id is not a stored one (M6C-D33): refused, nothing recorded, by every tool that takes an
        # alternative id: the atlas removal, the tile brush and the terrain pattern brush.
        def state():
            return (history_of(), file_bytes(main), file_bytes(ground), cells(main, "Empty"), cells(main, "Terrain"), alternatives_of(0))

        entries = (
            ("tileset_tiles_remove", lambda alternative: {"path": ground, "source": 0, "tiles": [{"atlas_coords": [1, 0], "alternative": alternative}], "save": True}),
            ("tilemap_paint", lambda alternative: {"scene": main, "node": "Empty", "tool": "paint", "points": [[0, 0]], "tiles": [{"source": 0, "atlas_coords": [1, 0], "alternative": alternative}], "save": True}),
            ("tilemap_paint_terrain", lambda alternative: {"scene": main, "node": "Terrain", "tool": "paint", "points": [[2, 2]], "terrain_set": 0, "terrain": 0, "mode": "pattern",
                                                           "tile": {"source": 0, "atlas_coords": [1, 0], "alternative": alternative}, "save": True}))
        before = state()
        for tool, arguments in entries:
            for alternative in (4097, 8193, 16385):
                details = call(tool, arguments(alternative), "bad_argument")
                if details.get("reason") != "transformed_alternative":
                    problems.append("atlas: " + tool + " with alternative " + str(alternative) + " was refused as " + str(details.get("reason")))
                if state() != before:
                    problems.append("atlas: " + tool + " with alternative " + str(alternative) + " refused but changed a history, a file, a layer or the atlas")
        call("tileset_tiles_remove", {"path": ground, "source": 0, "tiles": [{"atlas_coords": [1, 0], "alternative": 5}], "save": True}, "not_found")
        if state() != before:
            problems.append("atlas: a refused removal changed a history, a file, a layer or the atlas")

    def previews_section():
        # RAH-X19: the Tiles editor makes its pattern previews on the main thread. Queue forty (the second pattern of the
        # TileSet is shown by the layer); a headless sandbox draws no frame, so the first preview's viewport waits in the
        # scene tree for its frame and thirty-nine previews wait in the queue, none of them attached. This is the last thing
        # the sandbox does: the shutdown that follows has to end all of it, exit with code 0 and print no warning (the
        # session checks the exit code and the logs).
        call("scene_open", {"path": main})
        queued = probe("preview_queue", scene=main, node="Ground", count=40)
        if queued.get("queued") != 40:
            raise DifferentialFailure("previews: " + json.dumps(queued))
        if probe("preview_state").get("previews_done") != 0:
            problems.append("previews: a preview came back in a headless sandbox, which draws no frame")

    # --- The second sandbox: the probe that makes the editor print errors of its own -----------------

    def stranded_section():
        call("scene_open", {"path": main})
        added = call("tileset_atlas_add", {"path": ground, "texture": "res://extra.png", "save": True})
        source = added["source"]
        call("tileset_tiles_auto", {"path": ground, "source": source, "mode": "create_opaque", "save": True})
        geometry = {"path": ground, "source": source, "property": "texture_region_size", "value": [24, 16]}
        before = (history_of(), file_text(ground), sources()[source])
        details = call("tileset_atlas_set_property", {**geometry, "save": True}, "conflict")
        if details.get("reason") != "tiles_outside_texture":
            problems.append("stranded tiles: the saved edit was refused as " + str(details.get("reason")))
        if (history_of(), file_text(ground), sources()[source]) != before:
            problems.append("stranded tiles: the refused edit changed a history, the file or the source")
        # Unsaved, the edit is allowed and recoverable.
        call("tileset_atlas_set_property", {**geometry, "save": False})
        if sources()[source]["tiles_outside_texture"] < 1:
            problems.append("stranded tiles: a larger region size left no tile outside the texture")
        removed = call("tileset_tiles_auto", {"path": ground, "source": source, "mode": "remove_outside", "save": True})
        if removed["removed_count"] < 1 or sources()[source]["tiles_outside_texture"] != 0:
            problems.append("stranded tiles: remove_outside left tiles outside the texture")
        saved = file_text(ground)
        # Reopened: the stock editor loads the saved file without an error.
        dump, why = rah_reference.dump_structures(cfg.work / "stock", data, st["workspace"] / ".godot", {ground: saved.encode("utf-8")}, root / "reload",
                                                  rah_reference.isolated_env(root / "reload-user"), case)
        if dump is None:
            problems.append("stranded tiles: the saved TileSet does not load cleanly: " + why[:300])
        call("tileset_tiles_auto", {"path": ground, "source": source, "mode": "remove_outside", "save": True}, "conflict")
        undo(resource=ground, save=False)
        if sources()[source]["tiles_outside_texture"] < 1:
            problems.append("stranded tiles: one undo did not bring back the tiles outside the texture")

    # --- Sandboxes ---------------------------------------------------------------------------

    def session(label, sections, allowed=()):
        work = root / label
        c = None
        try:
            project = rah_reference.fresh_project(data, work / "project", case)
            differential_prepare(data, case, project)
            c = start_client(cfg, project, work / "data", "gate-differential-tile-" + label, env_overlay={"RAH_TEST_TOOLS": "1"}, test_tools=True)
            st["c"] = c
            initialize(c)
            info = call("host_info")
            value = info.get("project", {}).get("path")
            if info.get("ready") is not True or not isinstance(value, str) or not Path(value).is_dir():
                raise DifferentialFailure("sandbox workspace unavailable")
            st["workspace"] = Path(value)
            st["original"] = protocol_snapshot(st["workspace"])
            for name, run, *reset_after in sections:
                section(name, run, *reset_after)
        except DifferentialFailure as error:
            problems.append(str(error))
        except Exception:  # Never print transport/OS exception values, which can contain paths.
            problems.append("tile guard suite execution failed")
        finally:
            if c is not None:
                try:
                    if c.close() != 0:
                        problems.append(label + ": launcher shutdown failed")
                    # The editor's own exit code, as the launcher read it from the sandbox process.
                    exits = [line for line in c.stderr if "the sandbox exited on shutdown" in line]
                    if len(exits) != 1 or not exits[0].endswith("(exit code 0)"):
                        problems.append(label + ": the editor did not exit cleanly: " + json.dumps([re.sub(r"^\[rah\] ", "", line) for line in exits] or ["no exit report"]))
                    diagnostics = []
                    for log in sorted((work / "data").glob("workspaces/*/*/logs/*")):
                        if log.is_file():
                            text = log.read_text(encoding="utf-8", errors="replace")
                            diagnostics.extend(rah_reference.diagnostic_lines(text))
                            if re.search(r"the sandbox (stopped responding|exited during startup)", text):
                                problems.append(label + ": sandbox crashed or restarted")
                    diagnostics.extend(rah_reference.diagnostic_lines("\n".join(c.stderr)))
                    diagnostics = [line for line in diagnostics if not (allowed and line.startswith(allowed))]
                    if diagnostics:
                        problems.append(label + ": unexpected diagnostics: " + json.dumps(diagnostics)[:1200])
                except Exception:
                    problems.append(label + ": shutdown or log inspection failed")

    session("main", (("opacity", opacity_section), ("consecutive calls", isolation_section), ("unsaved edits", unsaved_section),
                     ("undo and redo", undo_section), ("tile set undo", tile_set_undo_section), ("built-in field", built_in_field_section),
                     ("inactive tab", inactive_tab_section), ("hidden layers", hidden_layer_section), ("limits", limits_section),
                     ("refused strokes", refused_stroke_section), ("busy", busy_section), ("random stream", random_stream_section), ("erased cells", erased_cells_section),
                     ("atlas sources", atlas_section), ("pattern previews", previews_section, False)))
    # The editor's own errors for an atlas whose region size left tiles outside its texture (stock code), allowed for
    # this probe's sandbox only.
    session("stranded", (("stranded tiles", stranded_section),),
            allowed=("ERROR: Cannot create tile. The tile is outside the texture", "ERROR: TileSetAtlasSource has no tile at",
                     "ERROR: The TileSetAtlasSource atlas has no tile at", "ERROR: Cannot set animation columns count",
                     "ERROR: Index p_frame_index = 0 is out of bounds"))
    return problems


def gate_differential(cfg: rah_build.Config, tmp: Path) -> None:
    if not (cfg.work / "stock" / CONSOLE_EXE).is_file():
        record("differential", False, "stock console binary missing; required for structural dumps")
        return
    try:
        data = rah_reference.load_cases()
        index = json.loads((DIFFERENTIAL_ROOT / "golden/index.json").read_text(encoding="utf-8"))
        ids = [c["id"] for c in data["cases"]]
        if (not ids or len(ids) != len(set(ids)) or set(ids) != set(index["cases"])
                or index.get("schema_version") != 1 or index.get("tag") != rah_build.REDOT_TAG
                or index.get("reference_series") != rah_build.reference_series_hash()):
            raise ValueError
        rules = rah_diff.load_expected_differences(known_ids=DIFFERENTIAL_DECISIONS)
    except Exception:
        record("differential", False, "case, golden index or expected-difference configuration invalid")
        return
    outcomes = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        futures = [pool.submit(differential_file_case if case["operation"] in rah_reference.FILE_OPERATIONS else differential_case,
                               cfg, tmp / "differential", data, case, index, rules)
                   for case in data["cases"]]
        for future in concurrent.futures.as_completed(futures):
            outcome = future.result()
            outcomes.append(outcome)
            print("[differential] " + outcome["id"] + ": " + outcome["status"], flush=True)
            for problem in outcome["problems"]:
                print("  " + problem, flush=True)
    unused = []
    for rule in rules:
        count = sum(o["rule_counts"].get(rule, 0) for o in outcomes)
        print("[differential] expected difference " + rule.id + " | " + rule.case_glob + " | " + ("log:" if rule.channel == "log" else "") + rule.file_glob + " | " + rule.pattern.pattern + ": uses=" + str(count), flush=True)
        if count == 0:
            unused.append(rule)
    summary = []
    for operation in ("add", "instance", "rename", "reparent", "delete", "duplicate", "change_type", "save_branch", "attach_script", "detach_script", "set_property", "resource_set_property", "resource_create", "import_set_options",
                      "file_rename", "file_move", "file_duplicate", "file_delete",
                      "animation_key_insert", "animation_key_delete", "animation_key_move",
                      "sprite_art_create_sibling", "sprite_art_convert", "sprite_frames_add_from_sheet",
                      "sprite_frames_animation_add", "sprite_frames_animation_set",
                      *rah_reference.TILE_OPERATIONS):
        group = [o for o in outcomes if o["operation"] == operation]
        counts = [sum(o["status"] == status for o in group) for status in ("passed", "failed", "refused")]
        summary.append(operation + " " + "/".join(map(str, counts)))
    safety = differential_safety(cfg, tmp / "differential", data)
    for problem in safety:
        print("[differential] rollback safety: " + problem, flush=True)
    guards = differential_animation_guards(cfg, tmp / "differential", data)
    for problem in guards:
        print("[differential] animation guards: " + problem, flush=True)
    art_guards = differential_art_guards(cfg, tmp / "differential", data)
    for problem in art_guards:
        print("[differential] art guards: " + problem, flush=True)
    tile_guards = differential_tile_guards(cfg, tmp / "differential", data)
    for problem in tile_guards:
        print("[differential] tile guards: " + problem, flush=True)
    record("differential", not unused and not safety and not guards and not art_guards and not tile_guards and all(o["status"] != "failed" for o in outcomes),
           "passed/failed/refused: " + "; ".join(summary) + "; rollback safety " + ("ok" if not safety else str(len(safety)) + " problem(s)")
           + "; animation guards " + ("ok" if not guards else str(len(guards)) + " problem(s)")
           + "; art guards " + ("ok" if not art_guards else str(len(art_guards)) + " problem(s)")
           + "; tile guards " + ("ok" if not tile_guards else str(len(tile_guards)) + " problem(s)")
           + ("; unused expected differences: " + ", ".join(f"{rule.id} ({rule.case_glob})" for rule in unused) if unused else ""))
