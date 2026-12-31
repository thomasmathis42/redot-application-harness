"""Core foundation gates: boundary, extension API dump, bounded headless run and MCP relay."""

from __future__ import annotations

from pathlib import Path
import base64
import hashlib
import itertools
import json
import os
import secrets
import stat
import time
import zipfile

import check_boundary  # noqa: E402
import rah_build  # noqa: E402

from .common import CONSOLE_EXE, REPO, fresh_fixture, initialize, isolated_env, problem_lines, record, run_bounded, start_client
from .addons import AddonsFailure, addons_call, addons_reply, addons_request, addons_require
from .parity import parity_sandbox_diagnostics
from .collision import check_mesh_collision
from .aim import check_aim_3d
from .navigation import check_navigation_3d
from .motion import check_motion_3d
from .view_3d import check_view_3d
from .agent_motion import check_agent_motion
from .atlas_readiness import check_atlas_readiness
from .resource_restore import check_nested_subresources, check_pending_subresources, check_resource_links, check_restored_subresources
from .save_retry import check_save_retry
from .source_edits import INNER, PART, check_script_inheritance, check_source_edits
from .check_pursuit import check_pursuit
from .checks_3d import check_checks_3d
from .trajectory import check_trajectory
from .physics_3d import check_physics_3d
from .physics_rays import check_physics_rays


def gate_boundary(cfg: rah_build.Config) -> None:
    import rah_package

    src = cfg.work / "src"
    def bounded_git(checkout, *args):
        code, out = run_bounded(["git", *args], checkout, dict(os.environ), 60)
        if code != 0:
            raise RuntimeError("boundary source inspection failed")
        return out
    head = bounded_git(src, "rev-parse", "HEAD").strip()
    problems = []
    if head != rah_build.REDOT_COMMIT:
        problems.append("engine checkout HEAD differs from the pinned commit")
    try:
        rah_package.check_build(cfg.work / "rah", src)
    except (OSError, ValueError):
        problems.append("RAH build marker or required artifact missing or unreadable")
    except RuntimeError as error:
        problems.append(str(error))
    original_git = check_boundary._git
    try:
        check_boundary._git = bounded_git
        problems.extend(check_boundary.check(src, rah_build.REDOT_COMMIT))
        changed = check_boundary.changed_files(src, rah_build.REDOT_COMMIT)
    finally:
        check_boundary._git = original_git
    record("boundary", not problems, f"{len(changed)} changed file(s); " + ("; ".join(problems[:5]) if problems else "all editor-only; binary provenance matches"))


def dump_api(exe: Path, tmp: Path) -> dict:
    tmp.mkdir(parents=True, exist_ok=True)
    code, out = run_bounded([str(exe), "--headless", "--audio-driver", "Dummy", "--quit-after", "2", "--dump-extension-api"], tmp, isolated_env(tmp / "user"), 300)
    f = tmp / "extension_api.json"
    if code != 0 or not f.exists():
        raise RuntimeError(f"--dump-extension-api failed (exit {code})")
    return json.loads(f.read_text(encoding="utf-8"))

IGNORED_HEADER_FIELDS = {"version_full_name", "version_hash"}


def api_header_problems(stock: dict, rah: dict) -> list[str]:
    problems = []
    # Redot emits its own header as well as the compatibility header.
    headers = {k for k in set(stock) | set(rah) if k.endswith("header")} | {"header", "redot_header"}
    required = {"version_major", "version_minor", "precision", "version_build"}
    for name in sorted(headers):
        sh, rh = stock.get(name, {}), rah.get(name, {})
        for key in sorted((set(sh) | set(rh) | required) - IGNORED_HEADER_FIELDS):
            if key not in sh or key not in rh or sh[key] != rh[key]:
                problems.append(f"{name}.{key} differs or is missing")
    return problems


def api_1_problems(classes: dict) -> list[str]:
    """Keep the original registration bindings callable, allowing additional names."""
    frozen = json.loads((REPO / "tests/fixtures/api_1/bindings.json").read_text(encoding="utf-8"))
    problems = []
    for expected in frozen:
        name = expected["name"]
        if name not in classes:
            problems.append(f"API 1 class {name} missing")
            continue
        actual = classes[name]
        for key, value in expected.items():
            if key in ("methods", "signals"):
                for member in value:
                    if member not in actual.get(key, []):
                        problems.append(f"API 1 binding {name}.{member['name']} changed or missing")
            elif actual.get(key) != value:
                problems.append(f"API 1 class {name}.{key} changed")
    return problems


def gate_api(cfg: rah_build.Config, tmp: Path) -> None:
    stock = dump_api(cfg.work / "stock" / CONSOLE_EXE, tmp / "api-stock")
    rah = dump_api(cfg.work / "rah" / CONSOLE_EXE, tmp / "api-rah")
    problems = api_header_problems(stock, rah)
    for key in sorted(set(stock) | set(rah)):
        if key.endswith("header") or key in ("classes", "singletons"):
            continue
        if stock.get(key) != rah.get(key):
            problems.append(f"'{key}' differs")
    s_classes = {c["name"]: c for c in stock["classes"]}
    r_classes = {c["name"]: c for c in rah["classes"]}
    problems.extend(api_1_problems(r_classes))
    for name, c in s_classes.items():
        if name not in r_classes:
            problems.append(f"class {name} is missing")
        elif r_classes[name] != c:
            problems.append(f"class {name} differs")
    added = sorted(set(r_classes) - set(s_classes))
    for name in added:
        if not name.startswith("RAH"):
            problems.append(f"unexpected new class {name}")
    s_single = {s["name"]: s for s in stock.get("singletons", [])}
    r_single = {s["name"]: s for s in rah.get("singletons", [])}
    for name, s in s_single.items():
        if r_single.get(name) != s:
            problems.append(f"singleton {name} differs or is missing")
    added_single = sorted(set(r_single) - set(s_single))
    for name in added_single:
        if not name.startswith("RAH"):
            problems.append(f"unexpected new singleton {name}")
    detail = f"{len(s_classes)} stock classes identical; API 1 bindings intact; added classes {added or 'none'}, singletons {added_single or 'none'}"
    record("api", not problems, ("; ".join(problems[:5]) if problems else detail)
           + "; ignored header fields: version_full_name, version_hash")


def gate_run(cfg: rah_build.Config, tmp: Path) -> None:
    project = fresh_fixture(tmp, "run-project")
    exe = cfg.work / "rah" / CONSOLE_EXE
    env = isolated_env(tmp / "run-user")
    details = []
    ok = True
    for phase in ("import", "clean"):
        code, out = run_bounded([str(exe), "--headless", "--editor", "--path", str(project), "--audio-driver", "Dummy", "--quit-after", "120"], project, env, 600)
        bad = problem_lines(out)
        ok = ok and code == 0 and not bad
        details.append(f"{phase}: exit {code}; {len(bad)} unexplained error/warning line(s)")
    record("run", ok, "; ".join(details))


def gate_mcp(cfg: rah_build.Config, tmp: Path) -> None:
    project = fresh_fixture(tmp, "mcp-project")
    c = start_client(cfg, project, tmp / "mcp-data", "gate-mcp")
    problems = []
    try:
        init = initialize(c)
        res = init.get("result", {})
        if res.get("protocolVersion") != "2025-06-18":
            problems.append(f"version negotiation returned {res.get('protocolVersion')}")
        if res.get("serverInfo", {}).get("name") != "rah":
            problems.append("serverInfo.name is not rah")

        lst = c.request("tools/list", timeout=900)
        names = [t["name"] for t in lst.get("result", {}).get("tools", [])]
        if "host_info" not in names:
            problems.append("tools/list lacks host_info")

        hi = c.request("tools/call", {"name": "host_info", "arguments": {}})
        sc = hi.get("result", {}).get("structuredContent", {})
        if hi.get("result", {}).get("isError") or sc.get("server") != "rah":
            problems.append("host_info failed")
        else:
            for k, want in (("mode", "data"), ("ready", True), ("session", "gate-mcp")):
                if sc.get(k) != want:
                    problems.append(f"host_info.{k} differs from expected value")
            if sc.get("redot", {}).get("tag") != rah_build.REDOT_TAG:
                problems.append("host_info.redot.tag differs from expected tag")

        bad = c.request("tools/call", {"name": "host_info", "arguments": {"verbose": True}})
        err = bad.get("error", {})
        if err.get("code") != -32602 or "verbose" not in err.get("message", ""):
            problems.append("unknown argument not refused by name")

        unk = c.request("tools/call", {"name": "no_such_tool", "arguments": {}})
        if unk.get("error", {}).get("code") != -32602:
            problems.append("unknown tool not refused with -32602")

        if "result" not in c.request("ping"):
            problems.append("ping failed")

        c.send_raw(json.dumps([{"jsonrpc": "2.0", "id": 99, "method": "ping"}]))
        batch = c.wait_for(lambda m: "error" in m and m.get("id") is None, 30)
        if not batch or batch["error"].get("code") != -32600:
            problems.append("batch request not refused with -32600")

        c.send_raw("{not json")
        pe = c.wait_for(lambda m: "error" in m and m.get("id") is None, 30)
        if not pe or pe["error"].get("code") != -32700:
            problems.append("parse error not reported with -32700")

        mid = c.request("tools/list")
        if mid.get("id") != c.next_id - 1 or not isinstance(mid.get("id"), int):
            problems.append("request id type not preserved")
    except Exception as e:  # noqa: BLE001
        problems.append(str(e) if isinstance(e, RuntimeError) else "inconclusive: gate operation failed")
    code = c.close()
    if code != 0:
        problems.append(f"launcher exit code {code}")
    problems.extend(mcp_blocked_call_problems(cfg, tmp))
    try:
        check_upgrade_hold(cfg, tmp)
        check_scene_context(cfg, tmp)
        check_project_switch(cfg, tmp)
        check_resource_readiness(cfg, tmp)
        check_restored_subresources(cfg, tmp)
        check_pending_subresources(cfg, tmp)
        check_resource_links(cfg, tmp)
        check_nested_subresources(cfg, tmp)
        check_native_dependencies(cfg, tmp)
        check_script_dependencies(cfg, tmp)
        check_script_restores(cfg, tmp)
        check_native_restores(cfg, tmp)
        check_uid_restores(cfg, tmp)
        check_named_restores(cfg, tmp)
        check_typed_restores(cfg, tmp)
        check_validated_classes(cfg, tmp)
        check_source_edits(cfg, tmp)
        check_script_inheritance(cfg, tmp)
        check_save_retry(cfg, tmp)
        check_partial_scene_save(cfg, tmp)
        check_atlas_readiness(cfg, tmp)
        check_project_create(cfg, tmp)
        check_authoring(cfg, tmp)
        check_delivery(cfg, tmp)
        check_batches(cfg, tmp)
        check_mesh_collision(cfg, tmp)
        check_aim_3d(cfg, tmp)
        check_navigation_3d(cfg, tmp)
        check_motion_3d(cfg, tmp)
        check_view_3d(cfg, tmp)
        check_physics_3d(cfg, tmp)
        check_trajectory(cfg, tmp)
        check_agent_motion(cfg, tmp)
        check_checks_3d(cfg, tmp)
        check_pursuit(cfg, tmp)
        check_physics_rays(cfg, tmp)
    except AddonsFailure as exc:
        problems.append(str(exc))
    record("mcp", not problems, "; ".join(problems[:6]) if problems else "initialize, tools/list, host_info, strict arguments, errors, ping, a pipelined ping and a 33 s blocking call, project creation, batch edits, signals, groups, shaders, mesh collision, 3D aiming, navigation bake and paths, skeleton info and animation library import, 3D view sampling, physics contacts, overlaps and rays, motion intervals and agent paths, movement, framing and pursuit checks, asset imports, switching, delivery and shutdown all as specified")


def check_native_dependencies(cfg: rah_build.Config, tmp: Path) -> None:
    """A later native copy still constrains revert after deletion and restart."""
    from .protocol import protocol_error_details, protocol_snapshot

    source = fresh_fixture(tmp, "native-source")
    data = tmp / "native-data"
    leaf, paint = "res://leaf.tres", "res://paint.material"
    outer, copy = "res://outer.tres", "res://copy.material"

    def call(tool, **args):
        return addons_call(client, tool, args)

    client = start_client(cfg, source, data, "native")
    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        material = {"class": "StandardMaterial3D"}
        call("resource_create", path=leaf, **material)
        call("resource_create", path="res://paint.res", **material, properties={"next_pass": {"resource": leaf}})
        call("file_rename", path="res://paint.res", name="paint.material")
        call("resource_create", path=outer, **material, properties={"next_pass": {"resource": paint}})
        addons_require(call("check_invariants", paths=[paint])["valid"], "native invariant check failed")
        before = protocol_snapshot(root)
        edit = call("resource_set_property", path=leaf, property="roughness", value=0.25)
        addons_require(edit["dependents_checked"] == [outer, paint], "native dependency chain incomplete")
        target = edit["transaction"]["id"]
        made = call("file_duplicate", path=paint, to=copy)["transaction"]["id"]
        removed = call("file_delete", paths=[copy])["transaction"]["id"]
        after = protocol_snapshot(root)
        addons_require(not (root / "copy.material").exists() and before != after, "native fixture unchanged")
    finally:
        addons_require(client.close() == 0, "native copy shutdown failed")
    first_stderr = client.stderr

    client = start_client(cfg, source, data, "native")
    try:
        initialize(client)
        transactions = call("transaction_list")
        refused = addons_call(client, "transaction_revert", {"id": target}, error="conflict")
        addons_require(protocol_error_details(refused).get("files") == [copy], "missing native copy conflict")
        addons_require(protocol_snapshot(root) == after and call("transaction_list") == transactions,
                       "refused native revert changed project or history")
        result = call("transaction_revert", id=target, cascade=True)
        newest = call("transaction_list")["transactions"][0]
        addons_require(result["reverted"] == 3 and newest["reverts"] == [removed, made, target]
                       and protocol_snapshot(root) == before, "native cascade did not restore original bytes")
        # An unreferenced binary can load without a type hint even after a suffix mismatch.
        call("resource_create", path="res://standalone.res", **material)
        call("file_rename", path="res://standalone.res", name="standalone.phymat")
        addons_require(call("check_invariants", paths=["res://standalone.phymat"])["valid"],
                       "renamed binary failed generic re-save")
    finally:
        addons_require(client.close() == 0, "native revert shutdown failed")
    problems = parity_sandbox_diagnostics(data, first_stderr + client.stderr, 2)
    addons_require(not problems, "native dependency diagnostics: " + str(problems))


def check_script_dependencies(cfg: rah_build.Config, tmp: Path) -> None:
    """A cascade must select the dependent revision, including across log upgrades."""
    from .protocol import protocol_error_details, protocol_snapshot

    source = fresh_fixture(tmp, "script-source")
    data = tmp / "script-data"
    base, child, other = "res://base.gd", "res://child.gd", "res://other.gd"
    plain = "extends Node2D\n"
    mention = plain + '# preload("base.gd")\nconst NOTE = "res://base.gd"\n'

    def call(tool, **args):
        return addons_call(client, tool, args)

    client = start_client(cfg, source, data, "scripts")
    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        shared = call("script_write", path=base, source=plain)
        first = call("script_write", path=child, source=mention)
        call("script_write", path="res://reader.gd", source='extends "child.gd"\n')
        second = call("script_write", path=child, source='extends "base.gd"\n', expected_sha256=first["sha256"])
        third = call("script_write", path=child, source='extends "base.gd"\n# revised\n', expected_sha256=second["sha256"])
        scene = "res://later.tscn"
        call("scene_create", path=scene, name="Later", type="Node2D")
        original_scene = (root / "later.tscn").read_bytes()
        attached = call("node_attach_script", scene=scene, nodes=["."], script=child)
        linked = call("script_write", path=other, source=plain + 'const BASE = preload("base.gd")\n')
        cut = call("script_write", path=other, source=plain, expected_sha256=linked["sha256"])
        expected = [w["transaction"]["id"] for w in (cut, linked, attached, third, second, shared)]
    finally:
        addons_require(client.close() == 0, "script dependency shutdown failed")
    first_stderr = client.stderr

    # Simulate pre-upgrade history. Only the last two child revisions use
    # the base. The reader was written while the child was independent.
    log = root.parent / "state/transactions/log.jsonl"
    entries = [json.loads(line) for line in log.read_bytes().splitlines()]
    for entry in entries:
        if any(change["path"] in (child, "res://reader.gd") for change in entry["changes"]):
            entry["dependencies"] = {}
            entry.pop("script_literals")
    log.write_bytes(b"".join(json.dumps(entry).encode() + b"\n" for entry in entries))

    client = start_client(cfg, source, data, "scripts")
    try:
        initialize(client)
        before, history = protocol_snapshot(root), call("transaction_list")
        refused = addons_call(client, "transaction_revert", {"id": expected[-1]}, error="conflict")
        addons_require(protocol_error_details(refused).get("files") == [child, scene, other], "script conflicts differ")
        addons_require(protocol_snapshot(root) == before and call("transaction_list") == history,
                       "refused script revert changed project or history")
        result = call("transaction_revert", id=expected[-1], cascade=True)
        newest = call("transaction_list")["transactions"][0]
        addons_require(result["reverted"] == len(expected) and newest["reverts"] == expected,
                       "script cascade selected the wrong revisions")
        addons_require((root / "child.gd").read_bytes() == mention.encode() and (root / "reader.gd").exists()
                       and (root / "later.tscn").read_bytes() == original_scene and not (root / "base.gd").exists()
                       and not (root / "other.gd").exists(), "script cascade restored the wrong files")
    finally:
        addons_require(client.close() == 0, "script revert shutdown failed")
    problems = parity_sandbox_diagnostics(data, first_stderr + client.stderr, 2)
    addons_require(not problems, "script dependency diagnostics: " + str(problems))


def check_script_restores(cfg: rah_build.Config, tmp: Path) -> None:
    """Protect dependencies of the versions a single-ID revert would restore."""
    from .protocol import protocol_error_details, protocol_snapshot

    source = fresh_fixture(tmp, "restore-source")
    data = tmp / "restore-data"
    plain = "extends RefCounted\n"
    base, child = "res://base.gd", "res://child.gd"
    leaf, mid, user = "res://leaf.gd", "res://mid.gd", "res://consumer.gd"
    runtime = plain + 'var optional = load("base.gd")\n'

    def call(tool, **args):
        return addons_call(client, tool, args)

    def rewrite(path, original):
        return call("script_write", path=path, source=plain, expected_sha256=original["sha256"])["transaction"]["id"]

    client = start_client(cfg, source, data, "restores")
    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        call("script_write", path=base, source=plain)
        linked = call("script_write", path=child, source='extends "base.gd"\n')
        optional = call("script_write", path="res://optional.gd", source=runtime)
        direct = rewrite(child, linked)
        soft = rewrite("res://optional.gd", optional)
        call("file_delete", paths=[base])

        call("script_write", path=leaf, source=plain)
        call("script_write", path=mid, source='extends "leaf.gd"\n')
        call("script_write", path=user, source=plain + 'const KIT = preload("mid.gd")\n')
        original = protocol_snapshot(root)
        removed = [call("file_delete", paths=[path])["transaction"]["id"] for path in (user, mid, leaf)]
    finally:
        addons_require(client.close() == 0, "restore setup shutdown failed")
    first_stderr = client.stderr

    client = start_client(cfg, source, data, "restores")
    try:
        initialize(client)
        before, history = protocol_snapshot(root), call("transaction_list")
        for target, files in ((direct, [base]), (removed[0], [mid, leaf])):
            refused = addons_call(client, "transaction_revert", {"id": target}, error="conflict")
            addons_require(protocol_error_details(refused).get("files") == files, "missing restored dependency")
            addons_require(protocol_snapshot(root) == before and call("transaction_list") == history,
                           "refused restore changed project or history")
        result = call("transaction_revert", id=removed[0], cascade=True)
        addons_require(result["reverted"] == 3 and call("transaction_list")["transactions"][0]["reverts"] == removed[::-1]
                       and protocol_snapshot(root) == original, "cascade lost script or sidecar bytes")
        call("transaction_revert", id=soft)
        addons_require((root / "optional.gd").read_bytes() == runtime.encode() and not (root / "base.gd").exists(),
                       "runtime load forced an optional file back")
        replacement = plain + "# replacement\n"
        call("script_write", path=base, source=replacement)
        call("transaction_revert", id=direct)
        addons_require((root / "base.gd").read_bytes() == replacement.encode()
                       and (root / "child.gd").read_bytes() == b'extends "base.gd"\n', "replacement changed")

        # A forward overlap restores another script. Its old base only
        # becomes necessary on the next pass, and only the last deletion
        # should be undone after a replacement.
        trigger = "res://trigger.gd"
        created = call("script_write", path=trigger, source=plain)
        changed = call("script_write", path=child, source='extends "trigger.gd"\n',
                       expected_sha256=linked["sha256"])
        call("file_delete", paths=[base])
        newest_base = plain + "# newest\n"
        call("script_write", path=base, source=newest_base)
        deleted = call("file_delete", paths=[base])
        expected = [w["transaction"]["id"] for w in (deleted, changed, created)]
        call("transaction_revert", id=expected[-1], cascade=True)
        addons_require(call("transaction_list")["transactions"][0]["reverts"] == expected
                       and (root / "base.gd").read_bytes() == newest_base.encode()
                       and (root / "child.gd").read_bytes() == b'extends "base.gd"\n'
                       and not (root / "trigger.gd").exists(), "nested cascade used the wrong base revision")
    finally:
        addons_require(client.close() == 0, "restore verification shutdown failed")
    problems = parity_sandbox_diagnostics(data, first_stderr + client.stderr, 2)
    addons_require(not problems, "script restore diagnostics: " + str(problems))


def check_native_restores(cfg: rah_build.Config, tmp: Path) -> None:
    """Follow saved native references after restart, including through a script preload."""
    from .protocol import protocol_error_details, protocol_snapshot

    source = fresh_fixture(tmp, "native-restore-source")
    data = tmp / "native-restore-data"
    script, scene = "res://part.gd", "res://part.tscn"
    user, paint, leaf = "res://consumer.gd", "res://paint.material", "res://leaf.tres"
    (source / "part.gd").write_bytes(b"extends Node\n")
    (source / "part.tscn").write_bytes(
        b'[gd_scene load_steps=2 format=3]\n\n[ext_resource type="Script" path="res://part.gd" id="1"]\n\n'
        b'[node name="Part" type="Node"]\nscript = ExtResource("1")\n')

    def call(tool, **args):
        return addons_call(client, tool, args)

    def remove(path):
        return call("file_delete", paths=[path])["transaction"]["id"]

    client = start_client(cfg, source, data, "nativerestore")
    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        material = {"class": "StandardMaterial3D"}
        call("resource_create", path=leaf, **material)
        call("resource_create", path="res://paint.res", **material, properties={"next_pass": {"resource": leaf}})
        call("file_rename", path="res://paint.res", name="paint.material")
        plain = "extends RefCounted\n"
        linked = call("script_write", path=user, source=plain + 'const PART = preload("part.tscn")\n')
        original = protocol_snapshot(root)
        edit = call("script_write", path=user, source=plain, expected_sha256=linked["sha256"])
        chain = [edit["transaction"]["id"], remove(scene), remove(script)]
        midway = protocol_snapshot(root)
        binary = [remove(paint), remove(leaf)]
    finally:
        addons_require(client.close() == 0, "native restore setup shutdown failed")
    first_stderr = client.stderr

    client = start_client(cfg, source, data, "nativerestore")
    try:
        initialize(client)
        before, history = protocol_snapshot(root), call("transaction_list")
        for target, files in ((chain[0], [scene, script]), (chain[1], [script]), (binary[0], [leaf])):
            refused = addons_call(client, "transaction_revert", {"id": target}, error="conflict")
            addons_require(protocol_error_details(refused).get("files") == files, "wrong native restore conflict")
            addons_require(protocol_snapshot(root) == before and call("transaction_list") == history,
                           "refused native restore changed project or history")
        for ids, expected in ((binary, midway), (chain, original)):
            result = call("transaction_revert", id=ids[0], cascade=True)
            addons_require(result["reverted"] == len(ids) and result["invariants"]["valid"]
                           and call("transaction_list")["transactions"][0]["reverts"] == ids[::-1]
                           and protocol_snapshot(root) == expected, "native cascade lost files or sidecars")

        remove(user)
        target = remove(scene)
        remove(script)
        replacement = "extends Node\n# replacement\n"
        call("script_write", path=script, source=replacement)
        result = call("transaction_revert", id=target)
        addons_require(result["reverted"] == 1 and result["invariants"]["valid"]
                       and (root / "part.gd").read_bytes() == replacement.encode(), "native replacement changed")
    finally:
        addons_require(client.close() == 0, "native restore verification shutdown failed")
    problems = parity_sandbox_diagnostics(data, first_stderr + client.stderr, 2)
    addons_require(not problems, "native restore diagnostics: " + str(problems))


def check_uid_restores(cfg: rah_build.Config, tmp: Path) -> None:
    """A restart must not lose UID-only references to deleted project files."""
    from .protocol import protocol_error_details, protocol_snapshot

    source = fresh_fixture(tmp, "uid-restore-source")
    data = tmp / "uid-restore-data"
    user = "res://consumer.gd"
    script, text, binary, image = "res://part.gd", "res://part.tres", "res://part.res", "res://part.png"
    paths = [script, text, binary, image]

    def call(tool, **args):
        return addons_call(client, tool, args)

    client = start_client(cfg, source, data, "uidrestore")
    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        for path in (text, binary):
            call("resource_create", path=path, **{"class": "StandardMaterial3D"})
        art = (REPO / "tests/fixtures/art2d/blob.png").read_bytes()
        call("asset_import", path=image, base64=base64.b64encode(art).decode("ascii"))
        uids = [call("resource_read", path=path)["uid"] for path in paths[1:]]
        addons_require(all(uid.startswith("uid://") for uid in uids), "missing fixture UID")
        preload = "".join(f'const ITEM_{i} = preload("{uid}")\n' for i, uid in enumerate(uids))
        call("script_write", path=script, source="extends RefCounted\n" + preload)
        uid = (root / "part.gd.uid").read_text().strip()
        consumer = f'''extends Node
const PART = preload("{uid}")
var loaded := false

func _ready() -> void:
    loaded = PART.ITEM_0 is StandardMaterial3D and PART.ITEM_1 is StandardMaterial3D and PART.ITEM_2 is Texture2D
'''
        call("script_write", path=user, source=consumer)
        original = protocol_snapshot(root)
        ids = [call("file_delete", paths=[path])["transaction"]["id"] for path in [user, *paths]]
        # Only the earlier deletion has the requested UID and the three preloads.
        replacement = call("script_write", path=script, source="extends RefCounted\n# replacement\n")
        addons_require((root / "part.gd.uid").read_text().strip() != uid, "replacement kept the old UID")
        ids.extend([replacement["transaction"]["id"], call("file_delete", paths=[script])["transaction"]["id"]])
    finally:
        addons_require(client.close() == 0, "UID restore setup shutdown failed")
    first_stderr = client.stderr

    client = start_client(cfg, source, data, "uidrestore")
    try:
        initialize(client)
        before, history = protocol_snapshot(root), call("transaction_list")
        refused = addons_call(client, "transaction_revert", {"id": ids[0]}, error="conflict")
        addons_require(protocol_error_details(refused).get("files") == paths, "incomplete UID restore conflict")
        addons_require(protocol_snapshot(root) == before and call("transaction_list") == history,
                       "refused UID restore changed project or history")
        result = call("transaction_revert", id=ids[0], cascade=True)
        addons_require(result["invariants"]["valid"] and protocol_snapshot(root) == original
                       and call("transaction_list")["transactions"][0]["reverts"] == ids[::-1],
                       "UID cascade lost files or sidecars")
        checked = call("script_validate", paths=[script, user])["scripts"]
        addons_require(len(checked) == 2 and all(row["valid"] and not row["errors"] for row in checked),
                       "restored UID preloads failed to resolve")
        scene = "res://uid_check.tscn"
        call("scene_build", path=scene, nodes=[dict(name="Root", type="Node", script=user)])
        run = call("game_run", scene=scene, duration=0.5, probes=[{"path": ".:loaded", "at": [0.25]}])
        addons_require(run["exit_code"] == 0 and not run["errors"] and run["probes"][0]["values"][".:loaded"] is True,
                       "restored UID preloads failed in the player")
    finally:
        addons_require(client.close() == 0, "UID restore verification shutdown failed")
    problems = parity_sandbox_diagnostics(data, first_stderr + client.stderr, 2)
    addons_require(not problems, "UID restore diagnostics: " + str(problems))


def check_named_restores(cfg: rah_build.Config, tmp: Path) -> None:
    """Restoring a script after a restart must find deleted bases and traits it only names."""
    from .protocol import protocol_error_details, protocol_snapshot

    source = fresh_fixture(tmp, "named-restore-source")
    data = tmp / "named-restore-data"
    # Only the base names the core. The consumer and decoy mention each other's
    # names in comments and strings, which must not count as references or declarations.
    scripts = {
        "consumer.gd": """# extends RestoreDecoy
extends RestoreBase
uses RestoreTrait
const NOTE := "uses RestoreDecoy"
var restored := false

func _ready() -> void:
    restored = base_value() == 6 and trait_value() == 5
""",
        "base.gd": """class_name RestoreBase
extends RestoreCore

func base_value() -> int:
    return core_value() * 2
""",
        "trait.gd": """trait_name RestoreTrait
extends Node

func trait_value() -> int:
    return 5
""",
        "core.gd": """class_name RestoreCore
extends Node

func core_value() -> int:
    return 3
""",
        "decoy.gd": """class_name RestoreDecoy
extends Node
# class_name RestoreCore
const NOTE := '''
class_name RestoreBase
trait_name RestoreTrait
'''
""",
    }
    for name, text in scripts.items():
        (source / name).write_bytes(text.encode())
    # A surviving backup is in the manifest but cannot supply a global class.
    backup = source / "backup"
    backup.mkdir()
    (backup / ".gdignore").write_bytes(b"")
    (backup / "base.gd").write_bytes((source / "base.gd").read_bytes())
    paths = ["res://" + name for name in scripts]
    user, needed, decoy = paths[0], paths[1:-1], "decoy.gd"

    def call(tool, **args):
        return addons_call(client, tool, args)

    client = start_client(cfg, source, data, "namedrestore")
    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        original = protocol_snapshot(root)
        addons_require(all(name + ".uid" in original for name in scripts), "missing fixture sidecar")
        ids = [call("file_delete", paths=[path])["transaction"]["id"] for path in paths]
    finally:
        addons_require(client.close() == 0, "named restore setup shutdown failed")
    first_stderr = client.stderr

    client = start_client(cfg, source, data, "namedrestore")
    try:
        initialize(client)
        before, history = protocol_snapshot(root), call("transaction_list")
        refused = addons_call(client, "transaction_revert", {"id": ids[0]}, error="conflict")
        addons_require(protocol_error_details(refused).get("files") == needed, "wrong named restore conflict")
        addons_require(protocol_snapshot(root) == before and call("transaction_list") == history,
                       "refused named restore changed project or history")
        result = call("transaction_revert", id=ids[0], cascade=True)
        # The decoy was deleted last and must stay deleted.
        expected = {name: digest for name, digest in original.items() if name not in (decoy, decoy + ".uid")}
        addons_require(result["reverted"] == 4 and result["invariants"]["valid"] and protocol_snapshot(root) == expected
                       and call("transaction_list")["transactions"][0]["reverts"] == ids[:-1][::-1],
                       "named cascade restored the wrong files or sidecars")
        checked = call("script_validate", paths=[user, *needed])["scripts"]
        addons_require(len(checked) == 4 and all(row["valid"] and not row["errors"] for row in checked),
                       "restored named scripts failed to resolve")
        scene = "res://named_check.tscn"
        call("scene_build", path=scene, nodes=[dict(name="Root", type="Node", script=user)])
        run = call("game_run", scene=scene, duration=0.5, probes=[{"path": ".:restored", "at": [0.25]}])
        addons_require(run["exit_code"] == 0 and not run["errors"] and run["probes"][0]["values"][".:restored"] is True,
                       "restored base or trait failed in the player")
    finally:
        addons_require(client.close() == 0, "named restore verification shutdown failed")
    problems = parity_sandbox_diagnostics(data, first_stderr + client.stderr, 2)
    addons_require(not problems, "named restore diagnostics: " + str(problems))


def check_typed_restores(cfg: rah_build.Config, tmp: Path) -> None:
    """Restoring a script after a restart must find deleted types it only annotates, constructs, reads statically or uses as values."""
    from .protocol import protocol_error_details, protocol_snapshot

    source = fresh_fixture(tmp, "typed-restore-source")
    data = tmp / "typed-restore-data"
    # Each type is named by one other script, in one place only. Only the part names the
    # core. The box and its size are only constructed. The factory is only named by a static
    # call and the limits only by a constant the factory reads. The source is only a bare
    # value in a variable initializer and the product only a bare return in the source. The
    # variable is not a constant because the analyzer rejects global classes there. The test
    # is only the left operand of a type test and the indexed class only the receiver of a
    # string index. The others are only annotated, with values from the scene. The consumer
    # names the decoy in comments, strings, a dictionary key, a member access, a parameter
    # whose own members share the names of the decoy's constant and static method, and a
    # parameter it returns as a bare value. Its inner class reads a constant of the decoy's
    # name inherited from a base script that is never deleted. The stats script has no class
    # name and the consumer needs its second global struct. The decoy's plain struct of that
    # name is local and must not count.
    scripts = {
        "consumer.gd": """extends Node
# var ghost: TypedDecoy = TypedDecoy.new()
const NOTE := "func ghost(value: TypedDecoy) -> TypedDecoy: return TypedDecoy.new()"
var labels := {TypedDecoy = 4}
var parts: Array[TypedPart] = []
var restored := false
var volume := 0
var built := 0
var shadowed := 0
var factory: Script = TypedSource
var produced := 0
var kept := 0
var tested := false
var indexed: Variant
var inherited := 0

class Heir extends TypedSurvivor:
    func limit() -> int:
        return TypedDecoy.LIMIT

func weigh(item: TypedItem) -> int:
    return item.mass()

func pack() -> TypedBag:
    return get_child(2)

func tally(stats: TypedStats) -> int:
    return stats.used * 10 + stats.slots

func shadow(TypedDecoy: Dictionary) -> int:
    return TypedDecoy.LIMIT * 10 + TypedDecoy.size()

func keep(TypedDecoy: int) -> int:
    return TypedDecoy

func _ready() -> void:
    parts.append(get_child(0))
    restored = parts[0].width() == 6 and weigh(get_child(1)) == 5 and pack().room() == 7 and labels.TypedDecoy == 4
    restored = restored and tally(get_child(3).stats()) == 94
    volume = TypedBox.new().volume()
    built = TypedFactory.create().limit
    shadowed = shadow({LIMIT = 4})
    produced = factory.product().new().amount()
    kept = keep(6)
    tested = TypedTest is Script
    indexed = TypedIndexed["LIMIT"]
    restored = restored and typeof(indexed) == TYPE_INT
    inherited = Heir.new().limit()
""",
        "part.gd": """class_name TypedPart
extends Node
@onready var core: TypedCore = get_child(0)

func width() -> int:
    return core.depth() * 2
""",
        "core.gd": """class_name TypedCore
extends Node

func depth() -> int:
    return 3
""",
        "item.gd": """class_name TypedItem
extends Node

func mass() -> int:
    return 5
""",
        "bag.gd": """class_name TypedBag
extends Node

func room() -> int:
    return 7
""",
        "stats.gd": """extends Node

struct_name TypedSpare:
    var unused: int

struct_name TypedStats:
    var used: int
    var slots: int = 4

func stats() -> TypedStats:
    return TypedStats.new(9)
""",
        "box.gd": """class_name TypedBox
extends RefCounted

func volume() -> int:
    var size := TypedSize.new(2)
    return size.width * size.height
""",
        "size.gd": """extends RefCounted

struct_name TypedSize:
    var width: int
    var height: int = 4
""",
        "factory.gd": """class_name TypedFactory
extends RefCounted
var limit := 0

static func create() -> TypedFactory:
    var made := TypedFactory.new()
    made.limit = TypedLimits.LIMIT + 1
    return made
""",
        "limits.gd": """class_name TypedLimits
extends RefCounted
const LIMIT := 11
""",
        "source.gd": """class_name TypedSource
extends RefCounted

static func product() -> Script:
    return TypedProduct
""",
        "product.gd": """class_name TypedProduct
extends RefCounted

func amount() -> int:
    return 14
""",
        "test.gd": """class_name TypedTest
extends RefCounted
""",
        "indexed.gd": """class_name TypedIndexed
extends RefCounted
const LIMIT := 17
""",
        "decoy.gd": """class_name TypedDecoy
extends Node
const LIMIT := 9

static func size() -> int:
    return 9

struct TypedStats:
    var used: int
""",
    }
    for name, text in scripts.items():
        (source / name).write_bytes(text.encode())
    helper_source = """extends Node
class Inner:
    func read() -> int: return 31
var value := Inner.new().read()
"""
    (source / "helper.gd").write_bytes(helper_source.encode())
    # The survivor stays out of the deletions, so its constant hides the decoy throughout.
    (source / "survivor.gd").write_bytes(b"""class_name TypedSurvivor
extends RefCounted
const TypedDecoy := {LIMIT = 23}
""")
    paths = ["res://" + name for name in scripts]
    user, needed, decoy = paths[0], paths[1:-1], "decoy.gd"

    def call(tool, **args):
        return addons_call(client, tool, args)

    client = start_client(cfg, source, data, "typedrestore")
    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        original = protocol_snapshot(root)
        addons_require(all(name + ".uid" in original for name in scripts), "missing typed fixture sidecar")
        # Dependents go first, so no deletion leaves a broken script behind.
        ids = [call("file_delete", paths=[path])["transaction"]["id"] for path in paths]
    finally:
        addons_require(client.close() == 0, "typed restore setup shutdown failed")
    first_stderr = client.stderr

    client = start_client(cfg, source, data, "typedrestore")
    try:
        initialize(client)
        before, history = protocol_snapshot(root), call("transaction_list")
        refused = addons_call(client, "transaction_revert", {"id": ids[0]}, error="conflict")
        addons_require(protocol_error_details(refused).get("files") == needed, "wrong typed restore conflict")
        addons_require(protocol_snapshot(root) == before and call("transaction_list") == history,
                       "refused typed restore changed project or history")
        result = call("transaction_revert", id=ids[0], cascade=True)
        # The decoy was deleted last and must stay deleted.
        expected = {name: digest for name, digest in original.items() if name not in (decoy, decoy + ".uid")}
        addons_require(result["reverted"] == 14 and result["invariants"]["valid"] and protocol_snapshot(root) == expected
                       and call("transaction_list")["transactions"][0]["reverts"] == ids[:-1][::-1],
                       "typed cascade restored the wrong files or sidecars")
        # Both scripts refer to their own inner classes. Validate before either
        # attachment route has had a chance to load a compiled script.
        before, history = protocol_snapshot(root), call("transaction_list")
        checked = call("script_validate", paths=[user, *needed])["scripts"]
        addons_require(len(checked) == 14 and all(row["valid"] and not row["errors"] for row in checked),
                       "restored type references failed to resolve")
        helper = "res://helper.gd"
        # The preview base would also be incompatible with the plain Helper node.
        override = helper_source.replace("extends Node", "extends Node2D").replace("return 31", "return 72")
        preview = call("script_validate", path=helper, source=override)
        addons_require(preview["scripts"][0]["valid"] and before == protocol_snapshot(root)
                       and history == call("transaction_list"), "preview changed scripts or history")
        scene = "res://typed_check.tscn"
        call("scene_build", path=scene, nodes=[
            dict(name="Root", type="Node", script=user),
            dict(name="Part", type="Node", script="res://part.gd"),
            dict(name="Core", type="Node", script="res://core.gd", parent="Part"),
            dict(name="Item", type="Node", script="res://item.gd"),
            dict(name="Bag", type="Node", script="res://bag.gd"),
            dict(name="Stats", type="Node", script="res://stats.gd"),
            dict(name="Helper", type="Node")])
        call("node_attach_script", scene=scene, nodes=["Helper"], script=helper)
        run = call("game_run", scene=scene, duration=0.5, probes=[
            {"path": path, "at": [0.25]} for path in (
                ".:restored", ".:volume", ".:built", ".:shadowed", ".:produced", ".:kept",
                ".:tested", ".:indexed", ".:inherited", "Helper:value")])
        addons_require(run["exit_code"] == 0 and not run["errors"]
                       and run["probes"][0]["values"] == {
                           ".:restored": True, ".:volume": 8, ".:built": 12, ".:shadowed": 41,
                           ".:produced": 14, ".:kept": 6, ".:tested": True, ".:indexed": 17,
                           ".:inherited": 23, "Helper:value": 31},
                       "restored types failed in the player")
    finally:
        addons_require(client.close() == 0, "typed restore verification shutdown failed")
    problems = parity_sandbox_diagnostics(data, first_stderr + client.stderr, 2)
    addons_require(not problems, "typed restore diagnostics: " + str(problems))


def check_validated_classes(cfg: rah_build.Config, tmp: Path) -> None:
    """Validation must not change which script classes the editor can construct."""
    from .protocol import protocol_error_details, protocol_snapshot

    source, data = fresh_fixture(tmp, "classes-source"), tmp / "classes-data"
    # A successful construction compiles its script. Give every route its own cold cache entry.
    body = """extends Node2D
class Inner:
    func read() -> int: return 31
@export var amount := 5
var computed := Inner.new().read()
"""
    scripts = {name: f"class_name Validated{name.title()}\n" + body
               for name in ("built", "added", "changed", "abstract")}
    scripts["abstract"] = "@abstract\n" + scripts["abstract"]
    scripts["built"] += "@export var payload: Resource\n"
    scripts["base"] = scripts["wrong"] = body
    for name in ("single", "batch", "inline"):
        scripts[name] = f"class_name Validated{name.title()}\n" + body.replace("Node2D", "Resource")
    for name, text in scripts.items():
        (source / f"{name}.gd").write_bytes(text.encode())

    def call(tool, **args):
        return addons_call(client, tool, args)

    client = start_client(cfg, source, data, "classes")
    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        before, history = protocol_snapshot(root), call("transaction_list")
        for name, text in scripts.items():
            args = {"path": f"res://{name}.gd"}
            if name in ("added", "base", "batch", "inline"):
                # The preview cannot serve as the saved node or resource base.
                args["source"] = text.replace("Node2D", "Node3D").replace("Resource", "Node3D").replace("31", "72")
            checked = call("script_validate", **args)["scripts"][0]
            addons_require(checked["valid"] and not checked["errors"], f"could not validate {name}")
        addons_require(protocol_snapshot(root) == before and call("transaction_list") == history,
                       "class validation changed files or history")

        scene = "res://classes.tscn"
        payload = {"new": "ValidatedInline", "properties": {"amount": 17}}
        style = {"new": "LabelSettings", "properties": {"font_size": 29}}
        call("scene_build", path=scene, nodes=[
            dict(name="Root", type="ValidatedBuilt", properties={"amount": 9, "payload": payload}),
            dict(name="Title", type="Label", properties={"label_settings": style}),
            dict(name="Change", type="Node"), dict(name="Child", type="Node2D"), dict(name="Plain", type="Node")])
        text = (root / "classes.tscn").read_text(encoding="utf-8")
        addons_require(text.count("[sub_resource ") == 2 and 'path="res://inline.gd"' in text
                       and {"amount = 17", "font_size = 29"} <= set(text.splitlines()), "inline resources missing")
        added = call("node_add", scene=scene, name="Added", type="ValidatedAdded")
        changed = call("node_change_type", scene=scene, nodes=["Change"], type="ValidatedChanged")
        base = dict(scene=scene, nodes=["Child"], new_script="res://child.gd", inherits='"res://base.gd"')
        before, history = protocol_snapshot(root), call("transaction_list")
        abstract = addons_call(client, "node_add", dict(scene=scene, type="ValidatedAbstract"), error="bad_argument")
        wrong = addons_call(client, "node_attach_script", dict(base, nodes=["Plain"], inherits='"res://wrong.gd"'),
                            error="bad_argument")
        for value, detail in ((payload, "property hint"), (dict(style, properties={"script": None}), "reserved")):
            bad = dict(name="Title", type="Label", properties={"label_settings": value})
            addons_call(client, "scene_build", dict(path="res://bad.tscn", nodes=[bad]),
                        error="bad_argument", mentions=detail)
        addons_require(protocol_error_details(abstract).get("reason") == "abstract"
                       and protocol_error_details(wrong).get("reason") == "incompatible_base"
                       and protocol_snapshot(root) == before and call("transaction_list") == history,
                       "refused creation changed files or history")
        child = call("node_attach_script", **base)
        addons_require(added["type"] == "Node2D" and added["script"] == "res://added.gd"
                       and changed["scripts"] == ["res://changed.gd"] and child["created"],
                       "wrong custom node scripts")
        expected = {".:amount": 9, ".:computed": 31, ".:payload:amount": 17, ".:payload:computed": 31,
                    "Title:label_settings:font_size": 29, "Added:computed": 31, "Change:computed": 31, "Child:computed": 31}
        run = call("game_run", scene=scene, duration=0.5, probes=[dict(path=key, at=[0.25]) for key in expected])
        addons_require(run["exit_code"] == 0 and not run["errors"] and run["probes"][0]["values"] == expected,
                       "saved script or inline resource failed in the player")

        for name in ("single", "batch"):
            spec = {"path": f"res://{name}.tres", "class": "Validated" + name.title(), "properties": {"amount": 29}}
            if name == "single":
                call("resource_create", **spec)
            else:
                call("resource_create_many", resources=[spec])
            saved = call("resource_read", path=spec["path"])
            # The editor can satisfy resource_read from its cache. Check the file as well.
            text = (root / f"{name}.tres").read_text(encoding="utf-8")
            addons_require(saved["script_class"] == spec["class"] and saved["properties"]["amount"] == 29
                           and f'path="res://{name}.gd"' in text and "amount = 29" in text.splitlines(),
                           "wrong custom resource after validation")
    finally:
        addons_require(client.close() == 0, "validated class shutdown failed")
    problems = parity_sandbox_diagnostics(data, client.stderr, 1)
    addons_require(not problems, "validated class diagnostics: " + str(problems))


def check_resource_readiness(cfg: rah_build.Config, tmp: Path) -> None:
    """A single saved file cannot certify other actions on the shared stack."""
    from .protocol import protocol_error_details

    source, other = fresh_fixture(tmp, "resource-source"), fresh_fixture(tmp, "resource-target")
    for name in "ab":
        (source / f"{name}.tres").write_text(
            '[gd_resource type="LabelSettings" format=3]\n\n[resource]\nfont_size = 20\n', encoding="utf-8")
    catalog = tmp / "resource-projects.json"
    catalog.write_text(json.dumps({"other": other.name}), encoding="utf-8")
    client = start_client(cfg, source, tmp / "resource-data", "resource", projects=catalog)
    scene, a, b = "res://main.tscn", "res://a.tres", "res://b.tres"

    def call(tool, **args):
        return addons_call(client, tool, args)

    def put(path, value, save=True):
        call("resource_set_property", path=path, property="font_size", value=value, save=save)

    def step(tool, path, save):
        call(tool, scene=scene, resource=path, save=save)

    def values(path, disk, memory):
        text = (root / path[6:]).read_text(encoding="utf-8")
        live = next(p["value"] for p in call("property_list", resource=path, limit=1000)["properties"]
                    if p["name"] == "font_size")
        addons_require(f"font_size = {disk}\n" in text and live == memory, "resource state differs: " + path)

    def ready(expected, label):
        addons_require(call("host_info")["upgrade_ready"] is expected, label + ": readiness differs")
        addons_require(call("editor_history", scene=scene)["global"]["unsaved"] is not expected,
                       label + ": global history differs")
        if expected:
            files = call("project_snapshot")["files"]
            addons_require(all(files[n] == hashlib.sha256((root / n).read_bytes()).hexdigest()
                               for n in ("a.tres", "b.tres")), label + ": snapshot differs")
        else:
            addons_call(client, "project_snapshot", error="busy")
            refusal = addons_call(client, "project_switch", {"project": "other"}, error="project_switch_blocked")
            addons_require(protocol_error_details(refusal)["unsaved"] is True, label + ": wrong blocker")

    def clean():
        call("scene_save", path=scene)
        ready(True, "scene save")

    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        call("node_set_property", scene=scene, node="Label", property="label_settings", value={"resource": a})
        clean()

        # 1. A saved edit, its saved undo and its saved redo are all ready.
        put(a, 24)
        values(a, 24, 24)
        ready(True, "saved edit")
        step("editor_undo", a, True)
        values(a, 20, 20)
        ready(True, "saved undo")
        step("editor_redo", a, True)
        values(a, 24, 24)
        ready(True, "saved redo")

        # 2. Saving B does not hide or write A's earlier edit.
        put(a, 28, save=False)
        ready(False, "unsaved edit")
        put(b, 24)
        values(a, 24, 28)
        values(b, 24, 24)
        ready(False, "edit behind another save")
        clean()
        values(a, 28, 28)

        # 3. An unsaved undo survives another commit that reuses its version.
        for save, value in ((True, 32), (False, 36)):
            put(a, value)
            step("editor_undo", a, False)
            ready(False, "unsaved undo")
            put(b, value, save=save)
            values(a, value, 28)
            ready(False, "undo behind another commit")
            clean()
            values(a, 28, 28)

        # 4. An unsaved redo survives another save.
        put(a, 40)
        step("editor_undo", a, True)
        step("editor_redo", a, False)
        values(a, 28, 40)
        ready(False, "unsaved redo")
        put(b, 40)
        ready(False, "redo behind another save")
        clean()

        # 5. Saving A after undoing B's newer action must not hide B.
        put(a, 44)
        put(b, 44)
        step("editor_undo", a, True)
        values(b, 44, 40)
        ready(False, "undo saved through another resource")
        clean()

        # 6. A scene edit discards global redo but not the unsaved undo.
        put(a, 48)
        step("editor_undo", a, False)
        call("node_set_property", scene=scene, node="Label", property="text", value="x", save=False)
        call("editor_undo", scene=scene, save=False)
        values(a, 48, 44)
        ready(False, "undo behind a scene edit")
        clean()

        # Conversely, a global commit discards scene redo without saving the scene.
        call("node_set_property", scene=scene, node="Label", property="text", value="saved")
        call("editor_undo", scene=scene, save=False)
        put(b, 49)
        state = call("editor_history", scene=scene)
        addons_require(state["unsaved"] and not state["global"]["unsaved"], "scene undo lost on global edit")
        addons_call(client, "project_snapshot", error="busy")
        clean()

        # 7. The first save of a resource action can happen on redo or undo.
        put(a, 50, save=False)
        step("editor_undo", a, False)
        ready(True, "undo to save point")
        step("editor_redo", a, True)
        ready(True, "first save via redo")
        step("editor_undo", a, False)
        values(a, 50, 44)
        ready(False, "undo after saved redo")
        step("editor_redo", a, False)
        ready(True, "return to saved redo")
        put(a, 51, save=False)
        clean()
        step("editor_undo", a, True)
        values(a, 50, 50)
        ready(True, "saved undo after scene save")
        step("editor_redo", a, False)
        values(a, 50, 51)
        ready(False, "redo after saved undo")
        clean()

        # A mismatched save can also invalidate a checkpoint behind the cursor.
        put(a, 54, save=False)
        put(b, 55, save=False)
        step("editor_undo", a, True)
        step("editor_undo", a, False)
        values(a, 54, 51)
        ready(False, "undo past mismatched save")
        clean()

        # Restoring bytes invalidates the saved position on either stack.
        def saved_change():
            result = call("resource_set_property", path=a, property="font_size", value=56)
            return result["transaction"]["id"]

        for undo_first in (False, True):
            tx = saved_change()
            if undo_first:
                tx = call("editor_undo", scene=scene, resource=a)["transaction"]["id"]
            call("transaction_revert", id=tx)
            ready(True, "revert saved Inspector action")
            addons_require(not call("editor_history", scene=scene)["global"]["actions"],
                           "stale global actions after resource revert")
            if undo_first:
                put(a, 51)

        tx = saved_change()
        other = call("resource_set_property", path=b, property="font_size", value=61)["transaction"]["id"]
        put(a, 58, save=False)
        history = call("editor_history", scene=scene)
        transactions = call("transaction_list")
        before = {name: (root / name).read_bytes() for name in ("a.tres", "b.tres")}
        for args in ({"id": tx}, {"to": tx - 1}, {"id": tx, "cascade": True}):
            addons_call(client, "transaction_revert", args, error="unsaved")
            addons_require(call("editor_history", scene=scene) == history and
                           call("transaction_list") == transactions and
                           all((root / name).read_bytes() == data for name, data in before.items()),
                           "refused revert changed files or history")
            values(a, 56, 58)
            ready(False, "refused resource revert")
        inverse = call("transaction_revert", id=other)["transaction"]["id"]
        call("transaction_revert", id=inverse)
        values(b, 61, 61)
        values(a, 56, 58)
        ready(False, "unrelated resource revert")
        call("transaction_revert", id=tx, discard=True)
        values(a, 51, 51)
        step("editor_undo", a, False)
        values(a, 51, 56)
        ready(False, "undo to a reverted save point")
        clean()

        # A dock rename carries the live edit to its native binary extension.
        native = (("paint.material", "StandardMaterial3D", "roughness"),
                  ("floor.phymat", "PhysicsMaterial", "friction"))

        def native_value(name, prop):
            props = call("property_list", resource="res://" + name, limit=1000)["properties"]
            return next(p["value"] for p in props if p["name"] == prop)

        for name, kind, prop in native:
            old = Path(name).with_suffix(".res").name
            path = "res://" + old
            call("resource_create", path=path, **{"class": kind}, properties={prop: 0.25})
            call("resource_set_property", path=path, property=prop, value=0.75, save=False)
            rename = call("file_rename", path=path, name=name)["transaction"]["id"]
            before = (root / name).read_bytes()
            history = call("editor_history", scene=scene)
            transactions = call("transaction_list")
            addons_call(client, "transaction_revert", {"id": rename}, error="unsaved")
            addons_require(not (root / old).exists() and (root / name).read_bytes() == before and
                           native_value(name, prop) == 0.75 and call("editor_history", scene=scene) == history and
                           call("transaction_list") == transactions, "revert lost pending edit to " + name)
            ready(False, "renamed resource")
            saved = call("scene_save", path=scene)["transaction"]["id"]
            ready(True, "saved renamed resource")
            if name == "paint.material":
                # Reloading the material must not give it the font's dirty state.
                put(a, 62, save=False)
                inverse = call("transaction_revert", id=saved)["transaction"]["id"]
                addons_require(native_value(name, prop) == 0.25, "material did not reload")
                call("transaction_revert", id=inverse)
                addons_require(native_value(name, prop) == 0.75, "material reload blocked the inverse")
                values(a, 56, 62)
                clean()

        call("resource_create", path="res://other.res", **{"class": "StandardMaterial3D"})
        call("resource_set_property", path="res://other.res", property="roughness", value=0.5)
        rename = call("file_rename", path="res://other.res", name="other.material")["transaction"]["id"]
        addons_require(call("editor_history", scene=scene)["global"]["actions"], "missing renamed action")
        call("transaction_revert", id=rename)
        addons_require(not call("editor_history", scene=scene)["global"]["actions"], "stale renamed action")

        # A discard removes the renamed file even when history keeps it alive.
        for tool, size in (("editor_undo", 63), ("editor_redo", 64)):
            original = (root / "other.res").read_bytes()
            removed = tool + ".material"
            put(a, size, save=False)
            call("resource_set_property", path="res://other.res", property="roughness", value=0.75, save=False)
            rename = call("file_rename", path="res://other.res", name=removed)["transaction"]["id"]
            if tool == "editor_redo":
                step("editor_undo", a, False)
            call("transaction_revert", id=rename, discard=True)
            history = call("editor_history", scene=scene)
            addons_call(client, tool, {"scene": scene, "resource": a, "save": False}, error="conflict")
            addons_require(call("editor_history", scene=scene) == history, "stepped a removed resource action")
            values(a, size - 1, size)
            clean()
            values(a, size, size)
            addons_require((root / "other.res").read_bytes() == original and not (root / removed).exists(),
                           "scene save recreated a discarded file")

        # A real switch, then a cold read. Keep this last.
        put(a, 52)
        ready(True, "before switch")
        addons_require(call("project_switch", project="other")["project_alias"] == "other", "switch failed")
        call("project_switch", project="initial")
        values(a, 52, 52)
        for name, _, prop in native:
            addons_require(native_value(name, prop) == 0.75, "save lost renamed edit to " + name)
    finally:
        addons_require(client.close() == 0, "resource readiness client shutdown failed")
    problems = parity_sandbox_diagnostics(tmp / "resource-data", client.stderr)
    addons_require(not problems, "resource history diagnostics: " + str(problems))


def check_partial_scene_save(cfg: rah_build.Config, tmp: Path) -> None:
    """A failed external write must preserve both the scene edit and the other file's live edit."""
    source = fresh_fixture(tmp, "partial-save")
    scene = "res://main.tscn"
    paths = ("res://first.tres", "res://second.tres")
    for path in paths:
        (source / path[6:]).write_text(
            '[gd_resource type="LabelSettings" format=3]\n\n[resource]\nfont_size = 20\n', encoding="utf-8")
    client = start_client(cfg, source, tmp / "partial-save-data", "partial-save",
                          env_overlay={"RAH_TEST_TOOLS": "1"}, test_tools=True)

    def call(tool, **args):
        return addons_call(client, tool, args)

    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        call("node_add", scene=scene, parent=".", type="Label", name="Other")
        for node, path in zip(("Label", "Other"), paths):
            call("node_set_property", scene=scene, node=node, property="label_settings", value={"resource": path})
        call("scene_save", path=scene)
        files = [root / path[6:] for path in (*paths, scene)]
        before = [f.read_bytes() for f in files]
        for size, path in enumerate(paths, 39):
            call("resource_set_property", path=path, property="font_size", value=size, save=False)
        call("node_set_property", scene=scene, node="Label", property="text", value="Retry text", save=False)

        locked = files[1]
        addons_require(locked.resolve().is_relative_to(tmp.resolve()), "unexpected save fixture location")
        mode = locked.stat().st_mode
        try:
            locked.chmod(mode & ~stat.S_IWRITE)
            addons_call(client, "scene_save", {"path": scene}, error="save_failed")
        finally:
            locked.chmod(mode)

        def check_pending():
            addons_require([f.read_bytes() for f in files] == before, "partial save left changed files")
            for size, path in enumerate(paths, 39):
                props = call("property_list", resource=path, limit=1000)["properties"]
                addons_require(any(p["name"] == "font_size" and p["value"] == size for p in props),
                               "partial save discarded an external edit")
            history = call("editor_history", scene=scene)
            addons_require(history["unsaved"] and history["global"]["unsaved"] and not call("host_info")["upgrade_ready"],
                           "partial save lost a pending edit")
            addons_call(client, "project_snapshot", error="busy")

        check_pending()
        # A later filesystem scan must not reload the restored bytes over pending edits.
        call("script_write", path="res://scan.gd", source="extends Node\n")
        check_pending()
        # A transaction can also reject an otherwise successful save.
        call("rah_test_inject", point="after_handler")
        addons_call(client, "scene_save", {"path": scene}, error="invariant_failed")
        check_pending()
        call("scene_save", path=scene)
        hashes = call("project_snapshot")["files"]
        for f, expected in zip(files, (b"font_size = 39", b"font_size = 40", b"Retry text")):
            data = f.read_bytes()
            addons_require(expected in data and hashes[f.name] == hashlib.sha256(data).hexdigest(),
                           "retry did not persist the pending edits")
        addons_require(call("host_info")["upgrade_ready"], "retry left the editor dirty")
    finally:
        addons_require(client.close() == 0, "partial save client shutdown failed")


def check_upgrade_hold(cfg: rah_build.Config, tmp: Path) -> None:
    """Exercise the real editor's last frame on cancellation and launcher EOF."""
    project = fresh_fixture(tmp, "hold-project")
    base = b"extends Node2D\n"
    (project / "base.gd").write_bytes(base)
    main = project / "main.gd"
    main.write_bytes(main.read_bytes().replace(b"extends Node2D", b'extends "base.gd"'))
    (project / "parts.gd").write_bytes((INNER + "    var other := 4\n").encode())
    (project / "part.gd").write_bytes(b'extends "parts.gd".Part\n')
    (project / "first.tscn").write_bytes(PART.encode())
    (project / "second.tscn").write_bytes(PART.replace("charges = 47", "charges = 52").encode())
    (project / "buffer.gdshader").write_text("shader_type spatial; // hold_buffer\n", encoding="utf-8")
    plugin = project / "addons/heartbeat"
    plugin.mkdir(parents=True)
    (plugin / "plugin.cfg").write_text('[plugin]\nname="Heartbeat"\nscript="plugin.gd"\n', encoding="utf-8")
    (plugin / "plugin.gd").write_text('''@tool
extends EditorPlugin

var pulse := 0
var buffer: CodeEdit
var next_step := 0

func _get_unsaved_status(for_scene: String) -> String:
    if FileAccess.file_exists("res://.godot/watch"):
        FileAccess.open("res://.godot/queried", FileAccess.WRITE).close()
        var watched := FileAccess.get_file_as_string("res://.godot/watch")
        if watched == "muted":
            var previous := Engine.print_error_messages
            Engine.print_error_messages = false
            push_error("intentional muted status error")
            Engine.print_error_messages = previous
        elif watched == "edit" and for_scene.is_empty():
            buffer.insert_text_at_caret(" ")
        elif for_scene == watched:
            return "private buffer status"
    return ""

func _process(_delta: float) -> void:
    var marker := "res://.godot/pulse" + str(pulse)
    if FileAccess.file_exists(marker):
        FileAccess.open(marker + ".ack", FileAccess.WRITE).close()
        pulse += 1
    var request := "res://.godot/buffer" + str(next_step)
    if not FileAccess.file_exists(request):
        return
    var step := FileAccess.get_file_as_string(request)
    match step:
        "edit_base":
            EditorInterface.edit_script(load("res://parts.gd"))
            buffer = EditorInterface.get_script_editor().get_current_editor().get_base_editor() as CodeEdit
            buffer.set_caret_line(2)
            buffer.set_caret_column(4)
            buffer.insert_text_at_caret("# ")
        "edit_cached", "saved_cached":
            if (ResourceLoader.get_cached_ref("res://parts.gd") as Script).source_code != buffer.text:
                return
        "script":
            EditorInterface.edit_script(load("res://main.gd"))
            buffer = EditorInterface.get_script_editor().get_current_editor().get_base_editor() as CodeEdit
        "shader":
            EditorInterface.edit_resource(load("res://buffer.gdshader"))
            buffer = null
        "find":
            for child: Node in EditorInterface.get_base_control().find_children("*", "CodeEdit", true, false):
                if (child as CodeEdit).text.contains("hold_buffer"):
                    buffer = child as CodeEdit
                    break
            if buffer == null:
                return
        "edit1": buffer.insert_text_at_caret("# pending\\n")
        "edit2": buffer.insert_text_at_caret(" ")
        "undo1", "undo2", "undo3", "undo_base": buffer.undo()
    if buffer != null and (buffer.get_version() != buffer.get_saved_version()) != step.begins_with("edit"):
        return
    next_step += 1
    FileAccess.open(request + ".ack", FileAccess.WRITE).close()
''', encoding="utf-8")
    with (project / "project.godot").open("a", encoding="utf-8") as stream:
        stream.write('\n[editor_plugins]\nenabled=PackedStringArray("res://addons/heartbeat/plugin.cfg")\n')
    token = secrets.token_hex(32)
    data = tmp / "hold-data"
    client = start_client(cfg, project, data, "hold", {"RAH_UPGRADE_TOKEN": token})

    def probe(key=None, *, ready=True):
        params = {"name": "host_info", "arguments": {}}
        if key is not None:
            params["_meta"] = {"rah/upgrade": key}
        reply = addons_request(client, "tools/call", params)
        info = addons_reply(reply)
        addons_require("private buffer status" not in json.dumps(reply) and
                       json.loads(reply["result"]["content"][0]["text"])["upgrade_ready"] is ready,
                       "handoff leaked a plugin message or reported inconsistent text readiness")
        held = reply["result"].get("_meta", {}).get("rah/upgrade_held")
        addons_require(info["upgrade_ready"] is ready, "unexpected readiness during handoff")
        addons_require(held is (True if ready and key == token else None), "incorrect editor hold acknowledgement")
        return info

    def processed(ack, timeout):
        deadline = time.monotonic() + timeout
        while not ack.exists() and time.monotonic() < deadline:
            time.sleep(0.02)
        return ack.exists()

    steps = itertools.count()

    def step(name):
        request = cache / f"buffer{next(steps)}"
        pending = cache / "pending"
        pending.write_text(name, encoding="utf-8")
        pending.replace(request)
        addons_require(processed(request.with_suffix(".ack"), 5), f"buffer step failed: {name}")

    try:
        initialize(client)
        initial = probe()
        cache = Path(initial["project"]["path"]) / ".godot"
        addons_require(cache.resolve().is_relative_to(data.resolve()), "heartbeat outside disposable workspace")
        probe(secrets.token_hex(32))
        (cache / "pulse0").touch()
        addons_require(processed(cache / "pulse0.ack", 5), "editor plugin did not start")
        probe(token)
        (cache / "pulse1").touch()
        addons_require(not processed(cache / "pulse1.ack", 1), "plugin ran during hold")
        addons_require(addons_request(client, "tools/list")["result"]["tools"] and processed(cache / "pulse1.ack", 5),
                       "discovery did not release the editor")
        scene = "res://main.tscn"
        addons_call(client, "node_set_property", dict(scene=scene, node="Label", property="text", value="edit", save=False))
        probe(token, ready=False)
        addons_call(client, "scene_save", {"path": scene})
        # Wait for background validation to cache the unsaved outer script.
        # Opening a second scene must not reparse it into either placeholder.
        first, second = "res://first.tscn", "res://second.tscn"
        addons_call(client, "scene_open", {"path": first})
        step("edit_base")
        step("edit_cached")
        addons_call(client, "scene_open", {"path": second})
        for path, expected in ((second, 52), (first, 47)):
            value = addons_call(client, "node_get_property", dict(scene=path, node=".", property="charges"))["value"]
            addons_require(value == expected, f"unsaved base displaced the override in {path}")
        step("undo_base")
        step("saved_cached")
        addons_call(client, "scene_save", {"path": first})
        addons_require(b"charges = 47" in (cache.parent / "first.tscn").read_bytes(), "override lost on save")
        for index, path in enumerate(("main.gd", "buffer.gdshader"), 1):
            step("script" if index == 1 else "shader")
            if index == 2:
                step("find")
            probe()
            step(f"edit{index}")
            if index == 1:
                # Reloading the scene must not apply this pending text to the cached child script.
                changed = addons_call(client, "script_write", dict(path="res://base.gd", source="extends Node2D\nvar count := 1\n",
                                                                    expected_sha256=hashlib.sha256(base).hexdigest()))
                addons_require(changed["stale_scripts"] == ["res://main.gd"], "dirty child script was recompiled")
            probe(ready=False)
            probe(token, ready=False)
            addons_call(client, "project_snapshot", error="busy")
            addons_call(client, "project_create", {"project": "blocked"}, error="project_switch_blocked")
            blocked = addons_call(client, "game_run", {"duration": 1, "screenshots": {"at": [0.5]}},
                                  error="mode_switch_blocked")
            addons_require("rah/mode_required" not in blocked.get("_meta", {}), "dirty buffer advertised a restart")
            step(f"undo{index}")
            if index == 1:
                restored = addons_call(client, "transaction_revert", {"id": changed["transaction"]["id"]})
                addons_require(not restored["stale_scripts"], "undone text remained in the script cache")
            probe()
            addons_require((cache.parent / path).read_bytes() == (project / path).read_bytes(), "buffer persisted")
        for path in ("", scene, "muted", "edit"):
            watch = cache / "watch"
            queried = cache / "queried"
            watch.write_text(path, encoding="utf-8")
            probe()
            probe(secrets.token_hex(32))
            addons_require(not queried.exists(), "public probe called a project status hook")
            probe(token, ready=False)
            addons_require(queried.exists(), "upgrade missed a plugin status hook")
            watch.unlink()
            queried.unlink()
            if path == "edit":
                probe(ready=False)
                step("undo3")
        addons_require(probe(token)["pid"] == initial["pid"], "handoff changed editor before shutdown")
        (cache / "pulse2").touch()
        addons_require(not processed(cache / "pulse2.ack", 1), "plugin ran before launcher EOF")
    finally:
        code = client.close()
    addons_require(code == 0 and not parity_sandbox_diagnostics(data, client.stderr, 1), "unclean editor handoff")
    addons_require((cache / "pulse2").exists() and not (cache / "pulse2.ack").exists(), "plugin ran at shutdown")


def check_scene_context(cfg: rah_build.Config, tmp: Path) -> None:
    """Use distinct paths for cold loads. Real instance diagnostics must survive."""
    project = fresh_fixture(tmp, "context-project", "playtest")
    source = (project / "viewport.tscn").read_text(encoding="utf-8")
    for tool in ("scene_read", "resource_read", "config_warnings"):
        (project / (tool + ".tscn")).write_text(source, encoding="utf-8")
    (project / "broken.tscn").write_text(source.replace('NodePath("Preview")', 'NodePath("Missing")'), encoding="utf-8")
    client = start_client(cfg, project, tmp / "context-data", "context")
    try:
        initialize(client)
        addons_call(client, "host_info")
        scene = {"scene": "res://main.tscn"}
        prop = dict(scene, node=".", property="visible")
        addons_call(client, "node_set_property", dict(prop, value=False, save=False))
        tabs = addons_call(client, "scene_list_open")
        history = addons_call(client, "editor_history", scene)
        addons_require(any(t["current"] and t["unsaved"] for t in tabs["scenes"]), "dirty tab missing")
        cursor = addons_call(client, "log_mark")["seq"]
        for tool in ("scene_read", "resource_read", "config_warnings"):
            addons_call(client, tool, {"path": "res://" + tool + ".tscn"})
        log = addons_call(client, "log_read", {"since": cursor, "errors_only": True})
        addons_require(not log["dropped"] and not log["lines"], "valid viewport read logged diagnostics")
        for tool in ("project_export", "game_run_template"):
            addons_call(client, tool, {"preset": "Windows Desktop"}, error="unsaved", mentions=scene["scene"])
        addons_require(addons_call(client, "scene_list_open") == tabs and
                       addons_call(client, "editor_history", scene) == history and
                       addons_call(client, "node_get_property", prop)["value"] is False, "unsaved edit changed")
        cursor = addons_call(client, "log_mark")["seq"]
        addons_call(client, "config_warnings", {"path": "res://broken.tscn"})
        log = addons_call(client, "log_read", {"since": cursor, "errors_only": True})
        addons_require(any("Path to node is invalid: 'Missing'" in line["text"] for line in log["lines"]),
                       "missing viewport diagnostic lost")
        addons_call(client, "editor_undo", scene)
        addons_require(addons_call(client, "node_get_property", prop)["value"] is True, "undo failed after reads")
    finally:
        addons_require(client.close() == 0, "scene context client shutdown failed")


def check_project_switch(cfg: rah_build.Config, tmp: Path) -> None:
    """Protect jobs and locks, then cross a project boundary with an edit queued behind the switch."""
    source = fresh_fixture(tmp, "switch-source", "addon_api")
    other = fresh_fixture(tmp, "switch-target")
    catalog = tmp / "projects.json"
    catalog.write_text(json.dumps({"other": other.name}), encoding="utf-8")
    data = tmp / "switch-data"
    client = start_client(cfg, source, data, "shared", projects=catalog, deny="network", allow_mode_switch=True)
    try:
        initialize(client)
        before = addons_call(client, "host_info")
        addons_call(client, "game_run", {"instances": ["server", "guest"], "network": {"host": "server"}},
                    error="denied", mentions="network")
        addons_call(client, "addons_enable", {"addons": ["rah_demo"]}, changed=True)
        job = addons_call(client, "rah_demo_slow", {"suspend": True})["job"]
        target = {"project": "other"}
        addons_call(client, "project_switch", target, error="project_switch_blocked", mentions=job)
        addons_call(client, "job_cancel", {"job": job, "force": True})
        addons_call(client, "project_switch", target, error="project_switch_blocked", mentions=job)
        addons_request(client, "tools/call", {"name": "job_result", "arguments": {"job": job}})
        peer = start_client(cfg, other, data, "shared")
        try:
            initialize(peer)
            addons_call(peer, "host_info")
            failed = client.request("tools/call", {"name": "project_switch", "arguments": target})
            addons_require(failed["result"].get("isError") and addons_call(client, "host_info")["pid"] == before["pid"],
                           "locked project displaced the current editor")
        finally:
            addons_require(peer.close() == 0, "lock holder did not shut down")
        label = dict(scene="res://main.tscn", node="Label", property="text")
        from .assets import stage_upload
        continuation = stage_upload(client)
        switch = client.send("tools/call", {"name": "project_switch", "arguments": target})
        edit = client.send("tools/call", {"name": "node_set_property", "arguments": dict(label, value="wrong")})
        reply = client.wait_for(lambda msg: msg.get("id") == switch, 120)
        addons_require(reply and reply.get("result", {}).get("structuredContent", {}).get("project_alias") == "other",
                       "project did not switch after lock release")
        queued = client.wait_for(lambda msg: msg.get("id") == edit, 30)
        addons_require(queued and queued.get("result", {}).get("isError") and "queued" in str(queued),
                       "pipelined edit was not rejected")
        after = addons_call(client, "host_info")
        addons_call(client, "asset_import_chunk", continuation, error="conflict")
        addons_require(after["denied"] == before["denied"] == ["network"] and not after["addons"],
                       "project switch lost policy or leaked add-ons")
        addons_require(addons_call(client, "node_get_property", label)["value"] == "RAH fixture", "queued edit leaked")
    finally:
        addons_require(client.close() == 0, "project switch client did not shut down")


def check_project_create(cfg: rah_build.Config, tmp: Path) -> None:
    """Build from an empty project and check refusal, editor history and resumption."""
    source = fresh_fixture(tmp, "create-source")
    client = start_client(cfg, source, tmp / "create-data", "create")

    def call(tool, **args):
        return addons_call(client, tool, args)

    def refused(tool, **args):
        reply = client.request("tools/call", {"name": tool, "arguments": args})
        addons_require(reply.get("result", {}).get("isError"), tool + " did not refuse invalid input")

    try:
        initialize(client)
        original = call("host_info")
        for alias in ("initial", "../escape", "bad.name"):
            refused("project_create", project=alias)
        addons_require(call("host_info")["pid"] == original["pid"], "invalid alias switched projects")
        new = call("project_create", project="blank")
        root = Path(new["project"]["path"])
        addons_require(root.is_relative_to(tmp) and new["project_alias"] == "blank" and
                       not (root / "main.tscn").exists(), "project was not blank")
        scene = "res://main.tscn"
        refused("scene_create", path="res://../escape.tscn", name="Game")
        call("scene_create", path=scene, name="Game")
        refused("scene_create", path=scene, name="Overwrite")
        node = dict(scene=scene, node=".")
        refused("node_set_properties", **node, properties={"visible": False, "unknown": 1})

        def check(visible, index):
            for key, value in (("visible", visible), ("z_index", index)):
                addons_require(call("node_get_property", **node, property=key)["value"] == value,
                               "unexpected batch value for " + key)

        check(True, 0)
        call("node_set_properties", **node, properties={"visible": False, "z_index": 3})
        check(False, 3)
        call("editor_undo", scene=scene, save=True)
        check(True, 0)
        call("editor_redo", scene=scene, save=True)
        check(False, 3)
        script = "res://game.gd"
        refused("script_write", path=script, source="extends ???")
        first = call("script_write", path=script, source="extends Node2D\n# A\n")
        updated = "extends Node2D\n# B\n"
        refused("script_write", path=script, source=updated)
        refused("script_write", path=script, source=updated, expected_sha256="0" * 64)
        second = call("script_write", path=script, source=updated, expected_sha256=first["sha256"])
        addons_require(first["sha256"] != second["sha256"] and second["transaction"], "script change missed")
        call("transaction_revert", id=second["transaction"]["id"])
        addons_require(call("script_validate", dir="res://")["scripts"][0]["sha256"] == first["sha256"],
                       "script revert failed")
        refused("asset_import", path="res://image.png", base64="!!!!")
        refused("asset_import", path="res://image.exe", base64="AAAA")
        art = (REPO / "tests/fixtures/art2d/blob.png").read_bytes()
        image = dict(path="res://image.png", base64=base64.b64encode(art).decode("ascii"))
        asset = call("asset_import", **image)
        refused("asset_import", **image)
        addons_require((root / "image.png").read_bytes() == art and
                       call("resource_read", path=image["path"])["import"]["importer"] == "texture",
                       "image bytes or texture import differ")
        call("transaction_revert", id=asset["transaction"]["id"])
        addons_require(not (root / "image.png").exists() and not (root / "image.png.import").exists(),
                       "image revert left files")
        for invalid in ("", "../outside", "tests/*,tools/*", 'bad"\n[preset.1]', "res://tests/*"):
            refused("export_preset_create", exclude_filter=[invalid])
        preset = call("export_preset_create", exclude_filter=["tests/*", "tools/*"])
        addons_require('exclude_filter="tests/*,tools/*"' in (root / "export_presets.cfg").read_text(),
                       "preset exclusion patterns differ")
        refused("export_preset_create")
        call("transaction_revert", id=preset["transaction"]["id"])
        addons_require(not (root / "export_presets.cfg").exists(), "preset revert failed")
        call("project_switch", project="initial")
        addons_require(call("project_create", project="blank")["project"]["path"] == new["project"]["path"],
                       "project did not resume")
        check(False, 3)
    finally:
        addons_require(client.close() == 0, "blank project client did not shut down")


def check_authoring(cfg: rah_build.Config, tmp: Path) -> None:
    """M9. Verify persisted edges in a real player and undo imported files with sidecars."""
    import io
    import struct
    import wave
    from .protocol import protocol_snapshot

    source = fresh_fixture(tmp, "authoring-project")
    client = start_client(cfg, source, tmp / "authoring-data", "authoring")

    def call(tool, **args):
        return addons_call(client, tool, args)

    def refuse(tool, args, error="bad_argument"):
        before = protocol_snapshot(root)
        addons_call(client, tool, args, error=error)
        addons_require(before == protocol_snapshot(root), tool + " changed files on refusal")

    def read():
        return call("scene_read", path=scene)

    def play(expected):
        run = call("game_run", scene=scene, duration=0.3, probes=[{"path": ".:hits", "at": [0.2]}])
        addons_require(run["exit_code"] == 0 and not run["errors"] and not run["warnings"]
                       and run["probes"][-1]["values"][".:hits"] == expected, "signal or group runtime differs")

    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        scene = "res://wiring.tscn"
        script = "res://wiring.gd"
        call("script_write", path=script, source=(
            "extends Node2D\nsignal activated(value: int)\nvar hits: int = 0\n"
            "func _ready() -> void:\n\tactivated.emit(3)\n\tactivated.emit(5)\n"
            "func record(value: int) -> void:\n\tif $Child.is_in_group(&\"crew\"):\n\t\thits += value\n"))
        call("scene_build", path=scene, nodes=[dict(name="Root", type="Node2D", script=script),
                                               dict(name="Child", type="Node2D")])
        group = dict(scene=scene, node="Child", group="crew", enabled=True)
        link = {"scene": scene, "from": ".", "signal": "activated", "to": ".", "method": "record", "enabled": True}
        refuse("node_set_group", dict(group, group="_hidden"))
        refuse("node_set_group", dict(group, node="../Child"))
        refuse("node_set_connection", dict(link, signal="missing"))
        refuse("node_set_connection", dict(link, method="missing"))
        refuse("node_set_connection", dict(link, method="hide"))
        refuse("node_set_connection", dict(link, method="set_position"))
        call("node_set_group", **group, save=False)
        addons_require(not read()["nodes"][1]["groups"], "unsaved group reached disk")
        call("scene_save", path=scene)
        addons_require(read()["nodes"][1]["groups"] == ["crew"], "group not persisted")
        call("editor_undo", scene=scene, save=True)
        addons_require(not read()["nodes"][1]["groups"], "group undo failed")
        call("editor_redo", scene=scene, save=True)
        addons_require(not call("node_set_group", **group)["changed"], "group repeat changed state")
        flags = dict(link, deferred=True, one_shot=True)
        added = call("node_set_connection", **flags)
        addons_require(added["changed"] and added["transaction"] and
                       not call("node_set_connection", **flags)["changed"], "connection repeat differs")
        refuse("node_set_connection", link, "conflict")
        call("scene_close", path=scene)
        call("scene_open", path=scene)
        edge, = read()["connections"]
        addons_require(edge["signal"] == "activated" and edge["method"] == "record" and edge["flags"] == 7,
                       "saved connection differs")
        play(3)
        call("node_set_connection", **dict(link, enabled=False))
        addons_require(not read()["connections"], "disconnect failed")
        play(0)
        call("editor_undo", scene=scene, save=True)
        addons_require(read()["connections"] == [edge], "undo lost connection flags")
        call("editor_redo", scene=scene, save=True)
        addons_require(not read()["connections"], "redo kept connection")
        call("node_set_connection", **link)
        play(8)
        call("node_set_group", **dict(group, enabled=False))
        play(0)
        native = {"scene": scene, "from": "Child", "signal": "visibility_changed", "to": ".", "method": "hide"}
        call("node_set_connection", **native, enabled=True)
        addons_require(any(c["from"] == "Child" and c["to"] == "." and c["method"] == "hide"
                           for c in read()["connections"]), "cross-node connection missing")
        call("node_set_connection", **native, enabled=False)

        shader = "res://effect.gdshader"
        code = "shader_type canvas_item;\nvoid fragment() { COLOR = vec4(1.0); }\n"
        refuse("shader_write", dict(path=shader, source=code.replace("vec4", "unknown")), "invalid_shader")
        refuse("shader_write", dict(path=shader, source='#include "outside"\n' + code), "unsupported")
        first = call("shader_write", path=shader, source=code)
        refuse("shader_write", dict(path=shader, source=code), "conflict")
        refuse("shader_write", dict(path=shader, source=code, expected_sha256="0" * 64), "conflict")
        second = call("shader_write", path=shader, source=code.replace("1.0", "0.5"), expected_sha256=first["sha256"])
        call("transaction_revert", id=second["transaction"]["id"])
        addons_require((root / "effect.gdshader").read_text() == code and first["shader_type"] == "canvas_item",
                       "shader revert differs")
        material = "res://effect.tres"
        call("resource_create", **{"path": material, "class": "ShaderMaterial",
                                   "properties": {"shader": {"resource": shader}}})
        call("node_set_property", scene=scene, node="Child", property="material", value={"resource": material})
        play(0)

        wav = io.BytesIO()
        empty = b"RIFF" + struct.pack("<I", 36) + b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 1, 8000, 16000, 2, 16)
        refuse("asset_import", dict(path="res://empty.wav", base64=base64.b64encode(empty + b"data" + bytes(4)).decode()))
        refuse("asset_import", dict(path="res://empty.mp3", base64=base64.b64encode(b"ID3" + bytes(100)).decode()),
               "import_failed")
        with wave.open(wav, "wb") as tone:
            tone.setparams((1, 2, 8000, 0, "NONE", ""))
            tone.writeframes(bytes(1600))
        data = struct.pack("<9f", 0, 0, 0, 1, 0, 0, 0, 1, 0)
        model = {"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
                 "meshes": [{"primitives": [{"attributes": {"POSITION": 0}}]}],
                 "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                                "min": [0, 0, 0], "max": [1, 1, 0]}],
                 "bufferViews": [{"buffer": 0, "byteLength": len(data)}], "buffers": [{"byteLength": len(data)}]}

        def glb(doc):
            raw = json.dumps(doc).encode()
            raw += b" " * (-len(raw) % 4)
            return (struct.pack("<4sIII4s", b"glTF", 2, len(raw) + len(data) + 28, len(raw), b"JSON")
                    + raw + struct.pack("<I4s", len(data), b"BIN\0") + data)

        external = glb(dict(model, buffers=[dict(uri="other.bin", byteLength=len(data))]))
        refuse("asset_import", dict(path="res://bad.glb", base64=base64.b64encode(external).decode()))
        font = (cfg.work / "src/thirdparty/fonts/JetBrainsMono_Regular.woff2").read_bytes()
        for ext, content, kind in [("wav", wav.getvalue(), "AudioStreamWAV"), ("woff2", font, "FontFile"),
                                   ("glb", glb(model), "PackedScene")]:
            before = protocol_snapshot(root)
            path = "res://asset." + ext
            refuse("asset_import", dict(path=path, base64="QUJD"))
            asset = call("asset_import", path=path, base64=base64.b64encode(content).decode("ascii"))
            addons_require(call("resource_read", path=path)["class"] == kind and
                           asset["sha256"] == hashlib.sha256(content).hexdigest(), "import differs for " + ext)
            call("transaction_revert", id=asset["transaction"]["id"])
            addons_require(protocol_snapshot(root) == before, "asset revert left files for " + ext)
        check_textured_imports(client, root, (cfg.work / "src/tests/data/images/icon.jpg").read_bytes())
    finally:
        addons_require(client.close() == 0, "authoring client did not shut down")


def check_textured_imports(client, root: Path, jpeg: bytes) -> None:
    """M10.2. Textured GLB imports, chunked uploads, exact rollback and refusals."""
    from .assets import CHUNK_BYTES, build_glb, chunk_args, glb_document, textured_glb, upload_asset
    from .protocol import protocol_error_details, protocol_snapshot

    def call(tool, **args):
        return addons_call(client, tool, args)

    def history():
        return [t["id"] for t in call("transaction_list")["transactions"]]

    def refuse(tool, args, why):
        before, ids = protocol_snapshot(root), history()
        reply = client.request("tools/call", {"name": tool, "arguments": args})
        addons_require(reply.get("result", {}).get("isError") or reply.get("error", {}).get("code") == -32602,
                       tool + " did not refuse " + why)
        addons_require(protocol_snapshot(root) == before and history() == ids, tool + " changed state on " + why)
        return reply.get("result", {})

    def check_import(path, data, receipt, before):
        name = path.removeprefix("res://")
        added = set(protocol_snapshot(root)) - set(before)
        addons_require(added == {name, name + ".import"}, "textured import left collateral files: "
                       + ", ".join(sorted(added - {name, name + ".import"})))
        addons_require((root / name).read_bytes() == data and receipt["sha256"] == hashlib.sha256(data).hexdigest()
                       and call("resource_read", path=path)["class"] == "PackedScene", "textured import differs")
        refuse("asset_import_chunk", chunk_args(path, data, 0), "existing file")
        call("transaction_revert", id=receipt["transaction"]["id"])
        addons_require(protocol_snapshot(root) == before, "textured revert was not exact for " + path)

    small = textured_glb()
    large = textured_glb(large=True)
    addons_require(4 << 20 < len(large) < 6 << 20, "large GLB size out of range")
    encoded = base64.b64encode(small).decode("ascii")

    # Single-call textured import: embedded texture only, no extracted images.
    before = protocol_snapshot(root)
    check_import("res://textured.glb", small, call("asset_import", path="res://textured.glb", base64=encoded), before)
    before = protocol_snapshot(root)
    photo = textured_glb(jpeg=jpeg)
    check_import("res://single.glb", photo, upload_asset(client, "res://single.glb", photo), before)

    # Path protection.
    for bad in ("res://../escape.glb", "res://.godot/x.glb", "user://x.glb", "res://x.exe", "res://project.godot",
                "/outside.glb"):
        refuse("asset_import", dict(path=bad, base64=encoded), "protected path " + bad)
        refuse("asset_import_chunk", chunk_args(bad, small, 0), "protected path " + bad)

    # Invalid texture, external and extension inputs.
    doc, blob = glb_document(small)
    image_view = doc["images"][0]["bufferView"]
    view = doc["bufferViews"][image_view]
    start = view["byteOffset"]
    corrupt = blob[:start] + b"\0" * view["byteLength"] + blob[start + view["byteLength"]:]
    invalid = {
        "corrupt texture": build_glb(doc, corrupt),
        "oversized image": build_glb(doc, blob[:start+16] + (4097).to_bytes(4, "big") + blob[start+20:]),
        "too many images": build_glb(dict(doc, images=doc["images"] * 33), blob),
        "missing texture": build_glb(dict(doc, materials=[{"normalTexture": {"index": 1}}]), blob),
        "invalid buffer view": build_glb(dict(doc, bufferViews=[dict(view, byteLength=len(blob)+1)]), blob),
        "missing image": build_glb(dict(doc, textures=[{"source": 5}]), blob),
        "external image": build_glb(dict(doc, images=[{"uri": "red.png"}]), blob),
        "data image": build_glb(dict(doc, images=[{"uri": "data:image/png;base64,AAAA"}]), blob),
        "external buffer": build_glb(dict(doc, buffers=[{"uri": "other.bin", "byteLength": len(blob)}]), blob),
        "required extension": build_glb(dict(doc, extensionsUsed=["EXT_unknown"],
                                             extensionsRequired=["EXT_unknown"]), blob),
    }
    for why, data in invalid.items():
        refuse("asset_import", dict(path="res://invalid.glb", base64=base64.b64encode(data).decode()), why)
        refuse("asset_import_chunk", chunk_args("res://invalid.glb", data, 0), why)

    # Offset, digest and size errors leave no transaction or file.
    path = "res://large.glb"
    digest = hashlib.sha256(large).hexdigest()
    refuse("asset_import_chunk", chunk_args(path, large, CHUNK_BYTES), "nonzero start")
    refuse("asset_import_chunk", chunk_args(path, large, 0, sha256=digest.upper()), "uppercase digest")
    refuse("asset_import_chunk", chunk_args(path, large, 0, sha256="0" * 63), "short digest")
    refuse("asset_import_chunk", chunk_args(path, large, 0, offset=-1), "negative offset")
    refuse("asset_import_chunk", chunk_args(path, large, 0, total_bytes=0), "zero total")
    refuse("asset_import_chunk", chunk_args(path, large, 0, total_bytes=(64 << 20) + 1), "oversize total")
    refuse("asset_import_chunk", chunk_args(path, large, 0, size=(4 << 20) + 1), "oversize chunk")
    refuse("asset_import_chunk", chunk_args(path, large, 0, base64="!!!!"), "bad base64")
    for key in ("path", "base64", "offset", "total_bytes", "sha256"):
        args = chunk_args(path, large, 0)
        del args[key]
        refuse("asset_import_chunk", args, "missing " + key)
    single = chunk_args(path, small, 0)
    refuse("asset_import_chunk", dict(single, total_bytes=len(small) - 1), "overrun")
    refuse("asset_import_chunk", dict(single, offset="0"), "string offset")
    refuse("asset_import_chunk", dict(single, base64="AB=="), "noncanonical padding")
    refuse("asset_import", dict(path=path, base64=base64.b64encode(large).decode()), "oversized single upload")
    refuse("asset_import_chunk", dict(single, sha256=hashlib.sha256(b"other").hexdigest()), "digest mismatch")

    # Partial uploads never touch the project or history.
    before, ids = protocol_snapshot(root), history()
    first = call("asset_import_chunk", **chunk_args(path, large, 0))
    addons_require(first["complete"] is False and first["next_offset"] == CHUNK_BYTES
                   and first["transaction"] is None, "partial receipt differs")
    addons_require(protocol_snapshot(root) == before and history() == ids, "partial upload changed state")
    conflict = refuse("asset_import_chunk", chunk_args(path, large, 2 * CHUNK_BYTES), "skipped offset")
    addons_require(protocol_error_details(conflict).get("next_offset") == CHUNK_BYTES, "resume offset differs")
    refuse("asset_import_chunk", chunk_args(path, large, CHUNK_BYTES, total_bytes=len(large) + 1), "size change")
    refuse("asset_import_chunk", chunk_args("res://other.glb", large, CHUNK_BYTES), "path change")
    refuse("asset_import_chunk", chunk_args(path, large, CHUNK_BYTES, sha256="0" * 64), "digest change")
    resumed = call("asset_import_chunk", **chunk_args(path, large, CHUNK_BYTES))
    addons_require(resumed["next_offset"] == 2 * CHUNK_BYTES, "could not resume a refused chunk")
    wrong = bytearray(large)
    wrong[-1] ^= 0xFF
    call("asset_import_chunk", **chunk_args(path, large, 0))  # offset zero restarts the transfer
    offset = CHUNK_BYTES
    while offset + CHUNK_BYTES < len(large):
        call("asset_import_chunk", **chunk_args(path, large, offset))
        offset += CHUNK_BYTES
    refuse("asset_import_chunk", chunk_args(path, bytes(wrong), offset, sha256=digest), "whole-file digest mismatch")
    addons_require(protocol_snapshot(root) == before and history() == ids, "failed upload changed state")

    # Large import and exact rollback.
    before = protocol_snapshot(root)
    check_import(path, large, upload_asset(client, path, large), before)


def check_batches(cfg: rah_build.Config, tmp: Path) -> None:
    """One write per batch, including dependency resolution and post-save rejection."""
    from .protocol import protocol_snapshot

    source = fresh_fixture(tmp, "batch-source")
    client = start_client(cfg, source, tmp / "batch-data", "batches",
                          env_overlay={"RAH_TEST_TOOLS": "1"}, test_tools=True)

    def call(tool, **args):
        return addons_call(client, tool, args)

    def history():
        return [t["id"] for t in call("transaction_list")["transactions"]]

    def reject(tool, args, *, inject=False, invalid_field=None):
        before, ids = protocol_snapshot(root), history()
        if inject:
            call("rah_test_inject", point="after_handler")
        reply = client.request("tools/call", {"name": tool, "arguments": args})
        result = reply.get("result", {})
        if invalid_field:
            error = reply.get("error", {})
            addons_require(error.get("code") == -32602 and invalid_field in error.get("message", ""),
                           tool + " missed invalid field")
        else:
            addons_require(result.get("isError") and (not inject or "invariant_failed" in json.dumps(result)),
                           tool + " missed batch rejection")
        addons_require(protocol_snapshot(root) == before and history() == ids, tool + " partial commit")

    def commit(tool, args):
        reject(tool, args, inject=True)
        ids = history()
        result = call(tool, **args)
        addons_require(history() == [result["transaction"]["id"], *ids], tool + " transaction count")
        return result

    def one_project_file(label):
        listed = call("file_list", pattern="project.godot", recursive=False)
        entries = [(f.get("path"), f.get("type")) for f in listed["files"]]
        addons_require(entries == [("res://project.godot", "ProjectSettings")],
                       f"expected one ProjectSettings entry {label}, got {entries}")

    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        before = protocol_snapshot(root)
        font = {"path": "res://font.tres", "class": "SystemFont"}
        style = {"path": "res://style.tres", "class": "LabelSettings",
                 "properties": {"font": {"resource": font["path"]}, "font_size": 32}}
        resources = {"resources": [font, style]}
        reject("resource_create_many", {"resources": []})
        reject("resource_create_many", {"resources": [font, dict(font, path="res://FONT.tres")]})
        reject("resource_create_many", {"resources": [font, dict(style, properties={"unknown": 1})]})
        reject("resource_create_many", {"resources": [dict(font, overwrite=True)]}, invalid_field="overwrite")
        built = commit("resource_create_many", resources)
        addons_require([r["path"] for r in built["resources"]] == [font["path"], style["path"]],
                       "resource order differs")
        reject("resource_create_many", resources)
        scene = "res://batch.tscn"
        base = {"name": "Root", "type": "Node2D"}
        label = {"name": "Title", "type": "Label", "parent": "Group",
                 "properties": {"label_settings": {"resource": style["path"]}, "text": "Ready"}}
        nodes = [base, dict(base, name="Group"), label]
        for bad in ([], [base, label], nodes + [label], nodes + [dict(base, name="Bad", script="res://../bad.gd")],
                    [base, dict(base, properties={"unknown": True})], [base] * 257):
            reject("scene_build", {"path": scene, "nodes": bad})
        created = commit("scene_build", {"path": scene, "nodes": nodes})
        reject("scene_build", {"path": scene, "nodes": nodes})
        addons_require(created["node_count"] == len(call("scene_read", path=scene)["nodes"]) == 3,
                       "scene node count differs")
        call("transaction_revert", id=created["transaction"]["id"])
        addons_require(not (root / "batch.tscn").exists() and (root / "font.tres").is_file(),
                       "scene revert changed the wrong batch")
        # History still records a later scene depending on these two resources.
        call("transaction_revert", id=built["transaction"]["id"], cascade=True)
        addons_require(protocol_snapshot(root) == before, "batch revert missed files")

        key, extra = "application/config/name", "rah/batch"
        settings = {"settings": {key: "Batch", extra: 7}, "create": True}
        old = call("settings_get", keys=[key, extra])
        reject("settings_set_many", {"settings": settings["settings"]})
        reject("settings_set_many", {"settings": {key: "Bad", "broken": 1}, "create": True})
        reject("settings_set_many", settings, inject=True)
        addons_require(call("settings_get", keys=[key, extra]) == old, "rejected settings still in memory")
        one_project_file("after rollback")
        saved = commit("settings_set_many", settings)
        addons_require(saved["values"] == settings["settings"], "batch settings differ")
        one_project_file("after settings_set_many")
        call("settings_set", key=key, value="Single")
        one_project_file("after settings_set")
        call("settings_set_many", settings={key: "Second", extra: 8})
        one_project_file("after a second batch")
        reverted = call("transaction_revert", id=saved["transaction"]["id"], cascade=True)
        addons_require(reverted["reverted"] == 3 and reverted.get("restart_recommended") is True,
                       "expected three settings edits reverted and a restart recommendation")
        addons_require(protocol_snapshot(root) == before, "settings revert missed project bytes")
        one_project_file("after cascade revert")
    finally:
        addons_require(client.close() == 0, "batch client did not shut down")


def check_delivery(cfg: rah_build.Config, tmp: Path) -> None:
    """Saved bytes survive edits and restarts. Only publish verified, fresh destinations."""
    from .protocol import protocol_snapshot

    source = fresh_fixture(tmp, "delivery-source")
    assets = source / "sub"
    assets.mkdir()
    (assets / "empty.txt").touch()
    (assets / "read me.txt").write_bytes(b"keep me")
    for name in (".env", ".env.local", "sign.pfx", "export_credentials.cfg"):
        (assets / name).write_bytes(b"private fixture")
    original = protocol_snapshot(source)
    data, root = tmp / "delivery-data", tmp / "delivered"
    session = "delivery"

    def call(name, /, **args):
        return addons_call(client, name, args)

    def refuse(name, /, **args):
        reply = client.request("tools/call", {"name": name, "arguments": args})
        addons_require(reply.get("result", {}).get("isError") is True, name + " accepted unsafe delivery")

    client = start_client(cfg, source, data, session, delivery_root=root)
    try:
        initialize(client)
        workspace = Path(call("host_info")["project"]["path"])
        expected = {k: v for k, v in protocol_snapshot(workspace).items()
                    if not k.startswith("sub/") or k.endswith(".txt")}
        snap = call("project_snapshot")
        key = snap["snapshot"]
        addons_require(snap["files"] == expected and snap["excluded"] >= 4, "snapshot exclusions differ")
        addons_require(call("project_snapshot")["snapshot"] == key, "snapshot identity changed")
        scene = "res://main.tscn"
        call("node_set_property", scene=scene, node="Label", property="text", value="Changed", save=False)
        refuse("project_snapshot")
        call("scene_save", path=scene)
        addons_require(call("project_snapshot")["snapshot"] != key, "saved edit missed")
    finally:
        addons_require(client.close() == 0, "snapshot client shutdown failed")

    client = start_client(cfg, source, data, session, delivery_root=root)
    try:
        initialize(client)
        call("host_info")
        for name in ("..", "../escape", "sub/child", "sub\\child", "aux", "bad.", ".hidden"):
            refuse("project_materialize", name=name, snapshot=key)
        refuse("project_package", name="ambiguous", snapshot=key, export_id="bad")
        refuse("project_package", name="missing")
        addons_call(client, "project_package", dict(name="unchecked", snapshot=key, verify=True),
                    error="verification_unavailable")
        refuse("artifact_collect", name="files", artifact_id="../escape")
        target = call("project_materialize", name="Game", snapshot=key)
        addons_require(Path(target["path"]) == root / "Game" and target["files"] == expected and
                       protocol_snapshot(root / "Game") == expected, "materialized source differs")
        refuse("project_materialize", name="Game", snapshot=key)
        bundle = call("project_package", name="Source", snapshot=key)
        path = root / "Source.zip"
        refuse("project_package", name="Source", snapshot=key)
        addons_require(hashlib.sha256(path.read_bytes()).hexdigest() == bundle["sha256"], "ZIP digest differs")
        with zipfile.ZipFile(path) as archive:
            addons_require(len(archive.namelist()) == len(expected) and
                           {n: hashlib.sha256(archive.read(n)).hexdigest() for n in archive.namelist()} == expected,
                           "ZIP contents differ")
        stored = workspace.parent / "state/snapshots" / key
        (stored / "main.gd").write_bytes(b"changed")
        refuse("project_materialize", name="tampered", snapshot=key)
        addons_require(set(root.iterdir()) == {path, root / "Game"}, "partial or unexpected delivery")
        os.link(workspace / "main.gd", workspace / "hardlink.txt")
        refuse("project_snapshot")
    finally:
        addons_require(client.close() == 0, "delivery client shutdown failed")

    client = start_client(cfg, source, data, "denied", deny="external_side_effects")
    try:
        initialize(client)
        call("host_info")
        snapshot = call("project_snapshot")["snapshot"]
        addons_call(client, "project_materialize", dict(name="blocked", snapshot=snapshot), error="denied")
        addons_require(not (data / "deliveries").exists(), "denied delivery wrote to disk")
    finally:
        addons_require(client.close() == 0, "denied client shutdown failed")
    client = start_client(cfg, source, data, "no-process", deny="external_process")
    try:
        initialize(client)
        call("host_info")
        snapshot = call("project_snapshot")["snapshot"]
        addons_call(client, "project_package", dict(name="blocked", snapshot=snapshot, verify=True), error="denied")
        addons_require(not (data / "deliveries").exists(), "process denial published an unchecked ZIP")
    finally:
        addons_require(client.close() == 0, "process denial client shutdown failed")
    addons_require(protocol_snapshot(source) == original, "delivery altered the source")


def mcp_blocked_call_problems(cfg: rah_build.Config, tmp: Path) -> list[str]:
    """A synchronous call that holds the editor past the 30 s write deadline (as a long export does)
    keeps the replies of the requests pipelined around it, in order, and the connection."""
    problems = []
    project = fresh_fixture(tmp, "mcp-block-project")
    c = None
    try:
        c = start_client(cfg, project, tmp / "mcp-block-data", "gate-mcp-block", env_overlay={"RAH_TEST_TOOLS": "1"}, test_tools=True)
        initialize(c)
        names = {tool["name"] for tool in c.request("tools/list", timeout=900).get("result", {}).get("tools", [])}
        addons_require("rah_test_block" in names, "blocking test tool missing")
        started = time.monotonic()
        first = c.send("ping")
        blocked = c.send("tools/call", {"name": "rah_test_block", "arguments": {"seconds": 33}})
        last = c.send("ping")
        wanted = {first, blocked, last}
        order = []
        replies = {}
        for _ in range(3):
            message = c.wait_for(lambda m: m.get("id") in wanted, 180)
            addons_require(message is not None, "a pipelined reply was lost")
            order.append(message["id"])
            replies[message["id"]] = message
        addons_require(time.monotonic() - started >= 33, "the blocking call returned early")
        addons_require(order == [first, blocked, last], "pipelined replies came out of order")
        addons_require(all("result" in replies[i] for i in order) and replies[blocked]["result"].get("isError") is not True, "a pipelined request failed")
        addons_require(replies[blocked]["result"]["structuredContent"].get("blocked_ms", 0) >= 33000, "the call did not block as long as asked")
        addons_require("result" in c.request("ping") and "result" in c.request("tools/call", {"name": "host_info", "arguments": {}}), "the connection did not survive the blocking call")
        addons_require(c.close() == 0, "blocked-call sandbox shutdown failed")
        stderr, c = c.stderr, None
        problems.extend(parity_sandbox_diagnostics(tmp / "mcp-block-data", stderr))
    except Exception as error:  # noqa: BLE001
        problems.append(str(error) if isinstance(error, (AddonsFailure, RuntimeError)) else "blocked-call checks failed")
    finally:
        if c is not None:
            try:
                if c.close() != 0:
                    problems.append("blocked-call sandbox shutdown failed")
            except Exception:  # noqa: BLE001
                problems.append("blocked-call sandbox cleanup failed")
    return problems
