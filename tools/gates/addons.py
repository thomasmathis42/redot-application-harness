"""Add-ons (M5a/M6a) gate: manifests, overlays, capabilities, jobs and generated tools."""

from __future__ import annotations

from pathlib import Path
import json
import math
import re
import time

import rah_build  # noqa: E402
import rah_crashes  # noqa: E402

from .common import CONSOLE_EXE, KNOWN_WARNINGS, MCPClient, addons_stock_diagnostic, canonical, crash_detail, fresh_fixture, initialize, isolated_env, record, run_bounded, start_client, stock_crash
from .protocol import protocol_error_code, protocol_snapshot
from .edit import edit_transaction_problems


class AddonsFailure(RuntimeError):
    """Fixed diagnostics only; server and process text must never reach reports."""


def addons_require(ok, label: str) -> None:
    if not ok:
        raise AddonsFailure(label)


def addons_request(c: MCPClient, method: str, params: dict | None = None,
                   *, changed: bool = False) -> dict:
    """Keep list_changed notifications even when they precede the response."""
    rid = c.send(method, params)
    seen = False

    def receive(message):
        nonlocal seen
        if message.get("method") == "notifications/tools/list_changed":
            seen = True
        return message.get("id") == rid

    reply = c.wait_for(receive, 120)
    addons_require(isinstance(reply, dict), "request response missing")
    if changed and not seen:
        seen = c.wait_for(lambda m: m.get("method") == "notifications/tools/list_changed", 5) is not None
    addons_require(not changed or seen, "list_changed missing")
    return reply


def addons_reply(reply: dict, error: str | None = None, mentions: str | None = None):
    result = reply.get("result", {})
    addons_require("error" not in reply, "unexpected protocol error")
    if error is not None:
        addons_require(result.get("isError") is True and protocol_error_code(result) == error,
                       "tool refusal differs")
        addons_require(mentions is None or mentions in json.dumps(result), "refusal detail missing")
        return result
    addons_require(result.get("isError") is not True, "tool call failed")
    addons_require("structuredContent" in result, "structured result missing")
    return result["structuredContent"]


def addons_call(c: MCPClient, name: str, args: dict | None = None,
                *, error: str | None = None, mentions: str | None = None, changed: bool = False):
    return addons_reply(addons_request(c, "tools/call", {"name": name, "arguments": args or {}},
                                      changed=changed), error, mentions)


def addons_generated(descriptor: dict, arguments: dict[str, str | None], description: str,
                     *, required: set[str] | None = None) -> None:
    schema = descriptor.get("inputSchema", {})
    props = schema.get("properties", {})
    addons_require(schema.get("type") == "object" and schema.get("additionalProperties") is False,
                   "generated schema is not strict")
    addons_require(set(props) == set(arguments), "generated argument names differ")
    addons_require(set(schema.get("required", [])) == (set(arguments) if required is None else required),
                   "generated required arguments differ")
    addons_require(all((props[key].get("type") == kind if kind is not None else
                        "type" not in props[key] and props[key].get("additionalProperties") is True)
                       for key, kind in arguments.items()),
                   "generated argument types differ")
    addons_require(descriptor.get("description", "").strip() == description, "generated docs differ")


def addons_status(data: dict, job, tool: str) -> None:
    addons_require(isinstance(data, dict) and data.get("job") == job and data.get("tool") == tool,
                   "job identity differs")
    addons_require(data.get("state") in {"running", "done", "failed", "cancelled"}, "job state differs")
    progress = data.get("progress")
    addons_require(type(progress) in (int, float) and math.isfinite(progress) and 0 <= progress <= 1,
                   "job progress differs")
    addons_require(isinstance(data.get("message"), str) and "started" in data and "finished" in data,
                   "job status fields missing")


def addons_wait_job(c: MCPClient, job, tool: str, *, cancel: bool = False,
                    during=None) -> dict:
    """Observe real intermediate progress before requesting the final result."""
    deadline = time.monotonic() + 30
    observed = cancelled = False
    previous = 0
    while time.monotonic() < deadline:
        status = addons_call(c, "job_status", {"job": job})
        addons_status(status, job, tool)
        addons_require(status["progress"] >= previous, "job progress regressed")
        previous = status["progress"]
        if status["state"] == "running" and 0 < previous < 1 and not observed:
            observed = True
            if during is not None:
                during()
            if cancel:
                addons_call(c, "job_cancel", {"job": job})
                cancelled = True
        if status["state"] != "running":
            addons_require(observed, "running progress not observed")
            addons_require(status["state"] == ("cancelled" if cancel else "done"), "job terminal state differs")
            addons_require(not cancel or cancelled, "job was not cancelled by client")
            return status
        time.sleep(0.02)
    raise AddonsFailure("job deadline exceeded")


def addons_stock_exit(code, flavor, completed, output, label, notes, *, marker="RAH addon fixture editor quit", identity=((), ())) -> list[str]:
    # Unlike other gates, this contract has no pre-marker diagnostic exceptions.
    shutdown = False
    bad, counts = [], {}
    known = []
    if flavor == "stock":
        for line in KNOWN_WARNINGS.read_text(encoding="utf-8").splitlines():
            if line.strip() and not line.lstrip().startswith((";", "#")):
                defect, expression = line.split("|", 1)
                if defect.strip().startswith("STOCK-"):
                    known.append((defect.strip(), re.compile(expression.strip())))
    for line in output.splitlines():
        if line == marker:
            shutdown = True
            continue
        if not re.search(r"\b(ERROR|WARNING|SCRIPT ERROR|SHADER ERROR)\b", line) and "Leaked instance" not in line and "ObjectDB instances leaked" not in line:
            continue
        defect = next((name for name, pattern in known if shutdown and completed and pattern.search(line)), None)
        if defect:
            counts[defect] = counts.get(defect, 0) + 1
        else:
            bad.append(line.strip())
    for defect, count in sorted(counts.items()):
        print(f"[NOTE] addons-stock/{defect}: {label} shutdown diagnostics: {count}", flush=True)
    if code == 0 and completed and not bad:
        return []
    crash = None
    if flavor == "stock" and completed and code in rah_crashes.AV_CODES:
        boundaries = list(re.finditer(r"(?m)^" + re.escape(marker) + r"\r?$", output))
        quit_end = boundaries[-1].end() if boundaries else None
        # Diagnostics still fail, and may never earn another attempt.
        crash = stock_crash(output, quit_end, label, notes if not bad else [], identity=identity)
        if crash.post_quit and crash.kind == "E21" and not bad:
            return []
    detail = f"exit {code}" if code != -999 else "timeout (exit -999)"
    if crash is not None:
        detail += "; " + crash_detail(crash)
    if bad:
        detail += "; " + "; ".join(addons_stock_diagnostic(line) for line in bad)
    if not completed:
        detail += "; orderly quit evidence missing"
    return [f"{label} failed ({detail})"]


def addons_stock(cfg: rah_build.Config, tmp: Path) -> list[str]:
    problems = []
    notes = []
    try:
        exe = cfg.work / "stock" / CONSOLE_EXE
        for editor, label in ((True, "stock import"), (False, "stock game")):
            for attempt in range(3):
                suffix = ("import" if editor else "game") + f"-{attempt}"
                project = fresh_fixture(tmp, "addons-stock-project-" + suffix, "addon_api")
                env = isolated_env(tmp / ("addons-stock-user-" + suffix))
                count = len(notes)
                if not editor:
                    # Each game trial gets a fresh imported copy, not a failed
                    # trial's cache. The preparatory import must also be clean.
                    prep = addons_stock_phase(exe, project, env, True, "stock game preparation", notes)
                    if prep:
                        if len(notes) != count and attempt < 2:
                            continue
                        problems.extend(prep)
                        break
                count = len(notes)
                failed = addons_stock_phase(exe, project, env, editor, label, notes)
                if not failed:
                    break
                if len(notes) == count or attempt == 2:
                    problems.extend(failed)
                    break
    except Exception:
        problems.append("stock check unavailable")
    return problems


def addons_stock_phase(exe, project, env, editor, label, notes, *, flavor="stock") -> list[str]:
    cmd = [str(exe), "--headless", "--audio-driver", "Dummy", "--path", str(project),
           "--quit-after", "120"]
    if editor:
        cmd.append("--editor")
    code, output = run_bounded(cmd, project, env, 120, merge_output=True)
    marker = "RAH addon fixture editor quit" if editor else "RAH addon fixture game quit"
    completed = marker in output.splitlines()
    if editor:
        cache = project / ".godot" / "global_script_class_cache.cfg"
        text = cache.read_text(encoding="utf-8") if cache.is_file() else ""
        completed = completed and all(re.search(r'"class":\s*&?"' + name + '"', text)
                                      for name in ("DemoMath", "DemoData"))
    return addons_stock_exit(code, flavor, completed, output, label, notes, marker=marker,
                             identity=rah_crashes.addon_identity(project))


def addons_rah_clean(cfg: rah_build.Config, tmp: Path) -> list[str]:
    # A separate clean session exercises the fixture and shutdown without the
    # intentional registration/handler errors in the protocol acceptance suite.
    project = fresh_fixture(tmp, "addons-rah-clean-project", "addon_api")
    env = isolated_env(tmp / "addons-rah-clean-user")
    env["RAH_ADDON_CLEAN_CHECK"] = "1"
    exe = cfg.work / "rah" / CONSOLE_EXE
    problems = addons_stock_phase(exe, project, env, True, "RAH import", [], flavor="rah")
    problems.extend(addons_stock_phase(exe, project, env, False, "RAH game", [], flavor="rah"))
    return problems

ADDON_MANUAL = {"rah_demo_" + name for name in ("echo", "fail", "write", "slow", "slow_write", "net")}

ADDON_GENERATED = {"rah_demo_add", "rah_demo_total", "rah_demo_setting"}


def addons_group(rows: list, enabled: bool, *, generated: bool) -> None:
    addons_require(isinstance(rows, list), "add-on groups missing")
    matches = [row for row in rows if row.get("id") == "rah_demo"]
    addons_require(len(matches) == 1, "fixture group missing or duplicated")
    group = matches[0]
    addons_require(group.get("enabled") is enabled, "group enabled state differs")
    expected = ADDON_MANUAL | (ADDON_GENERATED if generated else set())
    addons_require(set(group.get("tools", [])) == expected, "group tool membership differs")
    addons_require(set(group.get("generated", [])) == (ADDON_GENERATED if generated else set()),
                   "generated membership differs")


def addons_listing(c: MCPClient) -> dict:
    reply = addons_request(c, "tools/list")
    addons_require("error" not in reply and isinstance(reply.get("result", {}).get("tools"), list),
                   "tool listing missing")
    rows = reply["result"]["tools"]
    names = [row["name"] for row in rows]
    addons_require(len(names) == len(set(names)), "duplicate tool descriptors")
    return {row["name"]: row for row in rows}


def addons_transaction(data: dict, before: dict, after: dict, earlier: list, rows: list, tool: str) -> None:
    addons_require(set(after) - set(before) == {"demo_out.txt"}
                   and all(after.get(key) == value for key, value in before.items()), "write file delta differs")
    addons_require(not edit_transaction_problems(data, before, after), "write transaction envelope differs")
    transaction = data["transaction"]
    addons_require(len(rows) == len(earlier) + 1 and rows[1:] == earlier
                   and rows[0].get("id") == transaction["id"] and rows[0].get("tool") == tool,
                   "write transaction history differs")


def addons_game(data: dict) -> None:
    addons_require(data.get("exit_code") == 0 and data.get("ended_by") == "duration"
                   and data.get("errors") == [] and data.get("warnings") == [], "game run failed")
    addons_require("rah_demo_score_add" in data.get("game_tools", []), "game tool listing differs")
    rows = data.get("calls")
    addons_require(isinstance(rows, list) and len(rows) == 2, "game call rows missing")
    for row, t, score in zip(rows, (0, 0.1), (3, 8)):
        addons_require(row.get("tool") == "rah_demo_score_add" and row.get("t") == t
                       and type(row.get("frame")) is int and row["frame"] == round(t * 60)
                       and row.get("result") == {"score": score} and "error" not in row,
                       "game call result differs")


def addons_pending_cancel(c: MCPClient) -> None:
    job = addons_call(c, "rah_demo_slow", {"suspend": True})["job"]
    status = addons_call(c, "job_status", {"job": job})
    addons_require(status.get("state") == "running" and status.get("progress") == 0.25,
                   "suspended read job not running")
    run = c.send("tools/call", {"name": "game_run", "arguments": {"duration": 600, "timeout": 30}})
    cancelled = c.send("tools/call", {"name": "job_cancel", "arguments": {"job": job, "force": True}})
    result = c.send("tools/call", {"name": "job_result", "arguments": {"job": job}})
    waiting = {cancelled, result}
    replies = {}

    def receive(message):
        rid = message.get("id")
        addons_require(rid != run, "run finished before job controls")
        if rid in waiting:
            replies[rid] = message
            waiting.remove(rid)
        return not waiting

    addons_require(c.wait_for(receive, 20) is not None, "pending-run job controls timed out")
    addons_require(addons_reply(replies[cancelled]).get("state") == "cancelled", "forced cancel not immediate")
    addons_reply(replies[result], error="cancelled")
    stop = c.send("tools/call", {"name": "game_stop", "arguments": {}})
    waiting = {run, stop}
    replies = {}

    def finished(message):
        rid = message.get("id")
        if rid in waiting:
            replies[rid] = message
            waiting.remove(rid)
        return not waiting

    addons_require(c.wait_for(finished, 45) is not None, "run stop after cancellation timed out")
    ended = addons_reply(replies[run]).get("ended_by")
    addons_require(ended == "stopped", "cancellation changed run (ended_by " + str(ended)[:40] + ")")
    addons_require(addons_reply(replies[stop]).get("stopped") is True, "run stop failed")


def addons_suite(cfg: rah_build.Config, tmp: Path, *, deny: bool = False) -> list[str]:
    problems, c = [], None
    stage = "setup"
    project = None
    initial = None
    try:
        project = fresh_fixture(tmp, "addons-deny-project" if deny else "addons-project", "addon_api")
        initial = protocol_snapshot(project)
        c = start_client(cfg, project, tmp / "addons-data", "gate-addons-deny" if deny else "gate-addons",
                         env_overlay={"RAH_TEST_TOOLS": "1"}, deny="network" if deny else None, test_tools=True)
        init = initialize(c)
        addons_require("error" not in init and "result" in init, "initialization failed")
        info = addons_call(c, "host_info")
        addons_require(info.get("ready") is True, "sandbox not ready")
        addons_require(info.get("denied") == (["network"] if deny else []), "denied capabilities differ")
        workspace = Path(info["project"]["path"])
        addons_require(workspace.is_dir() and canonical(workspace) != canonical(project), "workspace unavailable")
        stage = "groups"
        hidden = addons_listing(c)
        core = {"host_info", "addons_enable", "addons_disable", "addons_list", "transaction_list", "game_run"}
        addons_require(core <= hidden.keys() and not (ADDON_MANUAL | ADDON_GENERATED | {"other_name"}) & hidden.keys(),
                       "initial tool visibility differs")
        core = set(hidden)
        addons_group(addons_call(c, "addons_list").get("value"), False, generated=False)
        addons_group(info.get("addons"), False, generated=False)
        addons_call(c, "rah_demo_echo", {"message": "hidden"}, error="not_enabled", mentions="addons_enable")
        addons_call(c, "addons_enable", {"addons": ["rah_demo"]}, changed=True)
        tools = addons_listing(c)
        addons_require(core <= tools.keys() and ADDON_MANUAL <= tools.keys(),
                       "enabled tool visibility differs")
        generated = ADDON_GENERATED <= tools.keys()
        addons_group(addons_call(c, "addons_list").get("value"), True, generated=generated)
        addons_group(addons_call(c, "host_info").get("addons"), True, generated=generated)
        # Exercise disable before later slices, then restore the enabled group.
        addons_call(c, "addons_disable", {"addons": ["rah_demo"]}, changed=True)
        disabled = addons_listing(c)
        addons_require(core == disabled.keys() and not (ADDON_MANUAL | ADDON_GENERATED) & disabled.keys(),
                       "disabled tool visibility differs")
        addons_group(addons_call(c, "addons_list").get("value"), False, generated=generated)
        addons_group(addons_call(c, "host_info").get("addons"), False, generated=generated)
        addons_call(c, "rah_demo_echo", {"message": "disabled"}, error="not_enabled", mentions="addons_enable")
        addons_call(c, "addons_enable", {"addons": ["rah_demo"]}, changed=True)
        addons_require(addons_listing(c) == tools, "re-enabled tool visibility differs")
        if deny:
            stage = "deny network"
            addons_call(c, "rah_demo_net", error="denied", mentions="network")
            addons_require(addons_call(c, "rah_demo_echo", {"message": "allowed"}) == {"message": "allowed"},
                           "unrelated tool denied")
            return problems
        stage = "prefix"
        addons_require("other_name" not in tools, "invalid prefix tool listed")
        refused = addons_request(c, "tools/call", {"name": "other_name", "arguments": {}})
        addons_require(refused.get("error", {}).get("code") == -32602, "invalid prefix tool callable")
        lines = addons_call(c, "log_read", {"limit": 1000}).get("lines", [])
        addons_require(any(row.get("error") is True and "other_name" in row.get("text", "")
                           and "rah_demo_" in row.get("text", "") for row in lines), "prefix refusal log missing")
        stage = "echo"
        addons_require(addons_call(c, "rah_demo_echo", {"message": "gate echo"}) == {"message": "gate echo"},
                       "echo result differs")
        addons_require(addons_call(c, "rah_demo_net") == {}, "default network capability refused")
        stage = "logged failure"
        reply = addons_request(c, "tools/call", {"name": "rah_demo_fail", "arguments": {}})
        addons_require("error" not in reply and reply.get("result", {}).get("isError") is True,
                       "null handler did not fail")
        log = reply["result"].get("_meta", {}).get("rah/log", [])
        addons_require(any(row.get("error") is True and "RAH demo failure" in row.get("text", "") for row in log),
                       "handler failure log missing")
        stage = "write transaction"
        before = protocol_snapshot(workspace)
        earlier = addons_call(c, "transaction_list", {"limit": 1000})["transactions"]
        write = addons_call(c, "rah_demo_write")
        after = protocol_snapshot(workspace)
        rows = addons_call(c, "transaction_list", {"limit": 1000})["transactions"]
        addons_transaction(write, before, after, earlier, rows, "rah_demo_write")
        addons_require((workspace / "demo_out.txt").read_bytes() == b"RAH demo\n", "written bytes differ")
        addons_call(c, "transaction_revert", {"id": write["transaction"]["id"]})
        addons_require(protocol_snapshot(workspace) == before, "write revert differs")
        stage = "slow job"
        job_tools = {"job_status", "job_result", "job_cancel", "job_list"}
        addons_require(job_tools <= hidden.keys() and job_tools <= tools.keys(), "job control tools missing")
        job = addons_call(c, "rah_demo_slow").get("job")
        addons_require(job is not None and not isinstance(job, bool), "job id missing")
        addons_wait_job(c, job, "rah_demo_slow")
        addons_require(addons_call(c, "job_result", {"job": job}).get("done") is True, "job result differs")
        stage = "cancel job"
        cancelled = addons_call(c, "rah_demo_slow").get("job")
        addons_require(cancelled is not None and cancelled != job, "job id reused")
        addons_wait_job(c, cancelled, "rah_demo_slow", cancel=True)
        stage = "write job lock"
        before = protocol_snapshot(workspace)
        earlier = addons_call(c, "transaction_list", {"limit": 1000})["transactions"]
        write_job = addons_call(c, "rah_demo_slow_write").get("job")
        addons_require(write_job is not None, "write job id missing")

        def while_running():
            addons_call(c, "rah_demo_write", error="busy")
            addons_call(c, "game_run", {"duration": 0.25, "timeline": [
                {"t": 0, "call": "rah_demo_score_add", "args": {"amount": 3, "write": True}}]}, error="busy")
            addons_require(not (workspace / "demo_game_out.txt").exists(), "busy game wrote a file")
            addons_require(addons_call(c, "rah_demo_echo", {"message": "read"}) == {"message": "read"},
                           "write job blocks reads")
            status = addons_call(c, "job_status", {"job": write_job})
            addons_status(status, write_job, "rah_demo_slow_write")
            addons_require(status["state"] == "running", "lock probe finished after job")

        addons_wait_job(c, write_job, "rah_demo_slow_write", during=while_running)
        result = addons_call(c, "job_result", {"job": write_job})
        after = protocol_snapshot(workspace)
        rows = addons_call(c, "transaction_list", {"limit": 1000})["transactions"]
        addons_transaction(result, before, after, earlier, rows, "rah_demo_slow_write")
        addons_call(c, "transaction_revert", {"id": result["transaction"]["id"]})
        addons_require(protocol_snapshot(workspace) == before, "write job revert differs")
        # A successful write after completion proves the lock was released.
        addons_call(c, "rah_demo_write")
        stage = "generated tools"
        addons_require(ADDON_GENERATED <= tools.keys(), "generated tools missing")
        addons_group(addons_call(c, "addons_list").get("value"), True, generated=True)
        addons_generated(tools["rah_demo_add"], {"a": "integer", "b": "integer"}, "Adds two integers.")
        addons_generated(tools["rah_demo_total"], {}, "Returns the sum of the stored integers.")
        docs = addons_call(c, "class_docs", {"class": "ProjectSettings", "members": ["get_setting"]})
        methods = [row for row in docs.get("methods", []) if row.get("name") == "get_setting"]
        addons_require(docs.get("source") == "doc_data" and len(methods) == 1
                       and bool(methods[0].get("description", "").strip()), "engine method docs missing")
        addons_generated(tools["rah_demo_setting"], {"name": "string", "default_value": None},
                         methods[0]["description"].strip(), required={"name"})
        addons_require(tools["rah_demo_setting"]["inputSchema"]["properties"]["default_value"].get("default", "missing")
                       is None, "generated default differs")
        addons_require(addons_call(c, "rah_demo_add", {"a": 7, "b": -2}) == {"value": 5}, "generated add result differs")
        addons_require(addons_call(c, "rah_demo_total") == {"value": 7}, "generated total result differs")
        addons_require(addons_call(c, "rah_demo_setting", {"name": "application/config/name"}) ==
                       {"value": "RAH Add-on API Fixture"}, "generated setting result differs")
        addons_require(addons_call(c, "rah_demo_setting", {"name": "rah_demo/missing", "default_value": {"fallback": [1, True]}})
                       == {"value": {"fallback": [1, True]}}, "generated Variant default result differs")
        # Use the existing test-only sandbox write tool, then revert its transaction.
        # No host-side sandbox write or new production write path is needed.
        before_reload = protocol_snapshot(workspace)
        addons_require("rah_test_write" in tools, "manifest write tool missing")
        manifest_path = "addons/rah_demo/rah_tools.cfg"
        manifest = (project / manifest_path).read_text(encoding="utf-8")
        altered = manifest.replace("[tool.add]", '[tool.add]\ndescription="Reloaded add description."', 1)
        reload_write = addons_call(c, "rah_test_write", {"path": "res://" + manifest_path, "text": altered}, changed=True)
        refreshed = addons_listing(c)
        addons_require(refreshed["rah_demo_add"]["description"] == "Reloaded add description.", "reloaded docs differ")
        addons_require(addons_call(c, "rah_demo_add", {"a": 7, "b": -2}) == {"value": 5}, "reloaded call differs")
        addons_group(addons_call(c, "addons_list").get("value"), True, generated=True)
        addons_call(c, "transaction_revert", {"id": reload_write["transaction"]["id"]}, changed=True)
        addons_generated(addons_listing(c)["rah_demo_add"], {"a": "integer", "b": "integer"}, "Adds two integers.")
        addons_require(protocol_snapshot(workspace) == before_reload, "manifest reload revert differs")
        stage = "game timeline"
        addons_game(addons_call(c, "game_run", {"duration": 0.25, "fps": 60, "timeline": [
            {"t": 0, "call": "rah_demo_score_add", "args": {"amount": 3}},
            {"t": 0.1, "call": "rah_demo_score_add", "args": {"amount": 5}}]}))
        stage = "pending-run forced cancel"
        addons_pending_cancel(c)
        stage = "disable group"
        addons_call(c, "addons_disable", {"addons": ["rah_demo"]}, changed=True)
        disabled = addons_listing(c)
        addons_require(core == disabled.keys() and not (ADDON_MANUAL | ADDON_GENERATED) & disabled.keys(),
                       "disabled tool visibility differs")
        addons_group(addons_call(c, "addons_list").get("value"), False, generated=True)
        addons_call(c, "rah_demo_echo", {"message": "disabled"}, error="not_enabled", mentions="addons_enable")
    except AddonsFailure as error:
        problems.append(stage + ": " + str(error))
    except Exception:
        problems.append(stage + ": operation failed")
    finally:
        if c is not None:
            try:
                if c.close() != 0:
                    problems.append("launcher shutdown failed")
            except Exception:
                problems.append("launcher cleanup failed")
        if project is not None and initial is not None:
            try:
                if protocol_snapshot(project) != initial:
                    problems.append("source fixture copy changed")
            except Exception:
                problems.append("source snapshot failed")
    return problems


def addons_m6_group(c: MCPClient, addon="rah_plain") -> dict:
    rows = addons_call(c, "addons_list").get("value", [])
    matches = [row for row in rows if row.get("id") == addon]
    addons_require(len(matches) == 1, "overlay fixture group missing or duplicated")
    return matches[0]


def addons_recommendation(reply: dict, tool: str, expected: bool) -> None:
    result = reply.get("result", {})
    rows = result.get("_meta", {}).get("rah/recommendations", [])
    addons_require(bool(rows) == expected, "recommendation repetition differs")
    if expected:
        addons_require(len(rows) == 1 and rows[0].get("kind") == "verified_adapter"
                       and rows[0].get("addon") == "rah_plain" and rows[0].get("tool") == tool
                       and bool(rows[0].get("reason")), "recommendation fields differ")
        if result.get("isError") is not True:
            addons_require(result.get("structuredContent", {}).get("recommendations") == rows,
                           "structured recommendation missing")


def addons_overlays(cfg: rah_build.Config, tmp: Path) -> list[str]:
    problems, c, project, initial = [], None, None, None
    stage = "setup"
    try:
        project = fresh_fixture(tmp, "overlays-project", "addon_api")
        initial = protocol_snapshot(project)
        c = start_client(cfg, project, tmp / "overlays-data", "gate-overlays",
                         env_overlay={"RAH_TEST_TOOLS": "1"}, test_tools=True)
        initialize(c)
        stage = "first-load notice"
        first = addons_request(c, "tools/call", {"name": "host_info", "arguments": {}})
        info = addons_reply(first)
        workspace = Path(info["project"]["path"])
        notices = info.get("notices", [])
        addons_require(len(notices) == 1 and notices[0].get("kind") == "manifest_missing"
                       and notices[0].get("addon") == "rah_plain"
                       and notices[0].get("tool") == "addons_manifest_draft", "manifest notice missing")
        addons_require("notices" not in addons_call(c, "host_info"), "manifest notice repeated")
        addons_require(addons_m6_group(c).get("manifest") == "missing", "missing state differs")
        stage = "draft inventory"
        draft = addons_call(c, "addons_manifest_draft", {"addon": "rah_plain", "limit": 1})
        addons_require(draft.get("total", 0) >= 3 and len(draft.get("inventory", [])) == 1
                       and draft.get("truncated") is True, "draft paging differs")
        draft = addons_call(c, "addons_manifest_draft", {"addon": "rah_plain"})
        adds = [row for row in draft.get("inventory", []) if row.get("class") == "OverlayMath" and row.get("method") == "add"]
        addons_require(len(adds) == 1 and adds[0].get("static") is True and adds[0].get("signature")
                       and adds[0].get("docs") and adds[0].get("return_type") == "int", "draft method inventory differs")
        addons_require(draft.get("format") and draft.get("porting_rule") and draft.get("refusal_rules")
                       and draft.get("drift_controls") and draft.get("coverage") == "calls the method, not the add-on's button",
                       "draft framework missing")
        stage = "validate and save overlay"
        overlay = "rah/addons/rah_plain/rah_tools.cfg"
        def section(key, method, obj="", cls="OverlayMath", readonly=True):
            return (f'\n[tool.{key}]\nclass="{cls}"\nmethod="{method}"\nobject="{obj}"\n'
                    + 'annotations={"readOnlyHint":' + str(readonly).lower() + '}\n')
        manifest = ('[rah]\napi=1\nid="rah_plain"\n'
                    + section("add", "add") + section("write", "mislabeled_write")
                    + section("corrupt", "corrupt", readonly=False)
                    + section("error", "logged_error") + section("external", "external_write", readonly=False)
                    + section("plugin", "plugin_value", "plugin:rah_plain", "EditorPlugin")
                    + section("autoload", "autoload_value", "autoload:OverlayAutoload", "Node")
                    + section("inherited_plugin", "get_editor_interface", "plugin:rah_plain", "EditorPlugin")
                    + section("inherited_node", "get_tree", "autoload:OverlayAutoload", "Node")
                    + section("inherited_object", "call", "plugin:rah_plain", "EditorPlugin"))
        refused = addons_call(c, "addons_manifest_save", {"addon": "rah_plain", "text": '[rah]\napi=2\n'}, error="unsupported")
        addons_require(not (workspace / overlay).exists(), "unsupported api wrote overlay")
        invalid = addons_call(c, "addons_manifest_save", {"addon": "rah_plain", "text": '[tool.bad]\nclass="Missing"\nmethod="x"\n'})
        addons_require(invalid.get("written") is False and len(invalid.get("rejected", [])) == 1
                       and not (workspace / overlay).exists(), "invalid-only save wrote overlay")
        saved = addons_call(c, "addons_manifest_save", {"addon": "rah_plain", "text": manifest})
        expected = {"rah_plain_" + key for key in ("add", "write", "corrupt", "error", "external", "plugin", "autoload")}
        addons_require(saved.get("written") is True and set(saved.get("accepted", [])) == expected
                       and len(saved.get("rejected", [])) == 3 and saved.get("transaction"), "saved entries or transaction differ")
        text = (workspace / overlay).read_text(encoding="utf-8")
        addons_require(text.count("pin=") == 7 and 'plugin_version="1.0"' in text, "pins or plugin_version absent")
        group = addons_m6_group(c)
        addons_require(group.get("manifest") == "overlay" and group.get("overlay") == "active"
                       and group.get("unpinned") == [] and group.get("stale_version") is False
                       and any(row.get("tool") == "rah_plain_write" for row in group.get("warnings", [])), "overlay state or rescan warning differs")
        handoff = addons_call(c, "handoff_prepare")
        addons_require(overlay in json.dumps(handoff), "handoff omitted overlay file")
        stage = "targets and recommendations"
        addons_call(c, "addons_enable", {"addons": ["rah_plain"]}, changed=True)
        addons_require(expected <= addons_listing(c).keys(), "overlay generated tools missing")
        addons_require(addons_call(c, "rah_plain_add", {"a": 4}).get("value") == 7, "overlay call differs")
        addons_require(addons_call(c, "rah_plain_plugin").get("value") == 23, "plugin instance differs")
        addons_require(addons_call(c, "rah_plain_autoload").get("value") == 29, "autoload instance differs")
        for tool in ("rah_plain_write", "rah_plain_corrupt", "rah_plain_error", "rah_plain_external"):
            for expected_recommendation in (True, False):
                reply = addons_request(c, "tools/call", {"name": tool, "arguments": {}})
                addons_reply(reply, "invariant_failed" if tool.endswith("corrupt") else None)
                addons_recommendation(reply, tool, expected_recommendation)
                if expected_recommendation:
                    reason = reply["result"]["_meta"]["rah/recommendations"][0]["reason"]
                    cause = {"rah_plain_write": "readOnlyHint", "rah_plain_corrupt": "invariant checker",
                             "rah_plain_error": "errors logged", "rah_plain_external": "isolated user/temp"}[tool]
                    addons_require(cause in reason, "recommendation cause differs")
            addons_require(not (workspace / "overlay_invalid.tscn").exists(), "rollback left invalid scene")
        stage = "version staleness"
        version = (project / "addons/rah_plain/plugin.cfg").read_text(encoding="utf-8").replace('version="1.0"', 'version="2.0"')
        addons_call(c, "rah_test_write", {"path": "res://addons/rah_plain/plugin.cfg", "text": version})
        addons_require(addons_m6_group(c).get("stale_version") is True
                       and addons_call(c, "rah_plain_add", {"a": 1}).get("value") == 4, "version revalidation differs")
        stage = "signature pin staleness"
        script = (project / "addons/rah_plain/math.gd").read_text(encoding="utf-8")
        script = script.replace("b: int = 3", "b: int = 5")
        addons_call(c, "rah_test_write", {"path": "res://addons/rah_plain/math.gd", "text": script})
        group = addons_m6_group(c)
        addons_require(any(row.get("tool") == "rah_plain_add" for row in group.get("stale", [])), "changed signature not stale")
        for expected_recommendation in (True, False):
            reply = addons_request(c, "tools/call", {"name": "rah_plain_add", "arguments": {"a": 1}})
            addons_reply(reply, "stale")
            addons_recommendation(reply, "rah_plain_add", expected_recommendation)
        stage = "shipped precedence and author pin"
        shipped = '[rah]\napi=1\nid="rah_plain"\n' + section("add", "add") + section("retire", "unregister_self")
        addons_call(c, "rah_test_write", {"path": "res://addons/rah_plain/rah_tools.cfg", "text": shipped})
        group = addons_m6_group(c)
        addons_require(group.get("manifest") == "shipped" and group.get("overlay") == "shadowed"
                       and set(group.get("unpinned", [])) == {"rah_plain_add", "rah_plain_retire"}
                       and set(group.get("generated", [])) == {"rah_plain_add", "rah_plain_retire"}, "shipped precedence differs")
        addons_call(c, "addons_manifest_save", {"addon": "rah_plain", "text": manifest}, error="unsupported")
        pinned = addons_call(c, "addons_manifest_pin", {"addon": "rah_plain"})
        addons_require(pinned.get("written") is True and set(pinned.get("accepted", [])) == {"rah_plain_add", "rah_plain_retire"}
                       and pinned.get("transaction") and addons_m6_group(c).get("unpinned") == [], "shipped pin differs")
        addons_require(addons_call(c, "rah_plain_add", {"a": 1}).get("value") == 6, "pinned shipped call differs")
        stage = "recommendation after owner removal"
        for expected_recommendation in (True, False):
            if not expected_recommendation:
                addons_call(c, "addons_enable", {"addons": ["rah_plain"]}, changed=True)
            reply = addons_request(c, "tools/call", {"name": "rah_plain_retire", "arguments": {}})
            addons_require(addons_reply(reply).get("value") == 1, "owner removal result differs")
            addons_recommendation(reply, "rah_plain_retire", expected_recommendation)
            addons_require(addons_m6_group(c).get("enabled") is False, "owner removal did not hide group")
    except AddonsFailure as error:
        problems.append(stage + ": " + str(error))
    except Exception:
        problems.append(stage + ": operation failed")
    finally:
        if c is not None:
            try:
                if c.close() != 0:
                    problems.append("overlay launcher shutdown failed")
            except Exception:
                problems.append("overlay launcher cleanup failed")
        if project is not None and initial is not None and protocol_snapshot(project) != initial:
            problems.append("overlay source fixture copy changed")
    return problems


def gate_addons(cfg: rah_build.Config, tmp: Path) -> None:
    problems = addons_suite(cfg, tmp)
    problems.extend(addons_suite(cfg, tmp, deny=True))
    problems.extend(addons_stock(cfg, tmp))
    problems.extend(addons_rah_clean(cfg, tmp))
    problems.extend(addons_overlays(cfg, tmp))
    record("addons", not problems, "; ".join(dict.fromkeys(problems)) if problems else
           "groups, prefix, handlers, transactions, jobs, denial, generated tools, timeline and stock load match")
