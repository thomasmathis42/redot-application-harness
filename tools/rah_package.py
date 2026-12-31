"""Build a portable Windows bundle and test its extracted copy before publishing locally."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import uuid
import zipfile

import rah_build as build
import rah_channel
from gates.common import MCPClient, REPO, gate_lock, initialize, isolated_env
from gates.protocol import protocol_snapshot
from gates.system import scan_bytes


def require(ok, reason: str) -> None:
    if not ok:
        raise RuntimeError(reason)


def payload(work: Path) -> dict[str, Path]:
    """An explicit list excludes local settings, caches, test inputs and debug symbols."""
    src, binaries = work / "src", work / "rah"
    files = {name: binaries / name for name in ["rah.exe", "build.json", *build.bin_manifest(src)]}
    for name in ("LICENSE.txt", "COPYRIGHT.txt", "LOGO_LICENSE.txt", "AUTHORS.md", "REDOT_AUTHORS.md"):
        files["licenses/" + name] = src / name
    for library in ("signalsmith-linear", "signalsmith-stretch"):
        files[f"licenses/{library}.txt"] = src / "thirdparty" / library / "LICENSE.txt"
    for name in ("LICENSE", "docs/CLIENTS.md", "docs/BRIDGE.md", "skill/SKILL.md", "skill/guide.md",
                 "skill/rah-addon-author/SKILL.md", "skill/rah-manifest/SKILL.md", "tools/rah_templates.py",
                 "tools/rah_verify.py", "tools/rah_channel.py", "tools/rah_run.py",
                 "tools/rah_check.py", "tools/rah_scenarios.py", "tools/rah_diagnose.py", "tools/rah_rules.py",
                 "tools/rah_groups.py", "tools/rah_causes.py", "tools/rah_locate.py", "tools/rah_repair.py",
                 "tools/rah_timeline.py", "tools/rah_submission.py",
                 "tools/rah_depth.py", "tools/rah_context.py",
                 "tools/rah_coverage.py", "tools/rah_boundaries.py", "tools/rah_travel.py", "tools/rah_inputs.py"):
        files[name] = REPO / name
    for name in ("editor_state.gd", "handoff.gd", "http_server.gd", "plugin.cfg", "plugin.gd"):
        key = "bridge/addons/rah_bridge/" + name
        files[key] = REPO / key
    for name in ("project.godot", "main.tscn", "main.gd"):
        files["example/" + name] = REPO / "tests/fixtures/minimal" / name
    files["README.md"] = REPO / "LOCAL.md"
    files["known_issues.json"] = REPO / "engine/modules/rah/data/known_issues.json"
    return files


def check_build(root: Path, src: Path) -> None:
    expected = build.editor_marker(build.artifact_hashes(root, build.bin_manifest(src)))
    expected["launcher"] = build.launcher_marker(root)
    require(json.loads((root / "build.json").read_bytes()) == expected,
            "build marker mismatch, rebuild the editor followed by the launcher")


def installed_files(root: Path) -> dict[str, str]:
    return build.artifact_hashes(root, [p.relative_to(root).as_posix() for p in root.rglob("*") if p.is_file()])


def check_files(root: Path, work: Path, *, portable: bool = False) -> None:
    needles = {"build": str(work), "repository": str(REPO), "profile": str(Path.home()),
               "account": os.environ.get("USERNAME", ""), "host": os.environ.get("COMPUTERNAME", "")}
    # The existing license notice may contain the same handle as
    # the local account. Allow that one occurrence only, never a second copy.
    account = needles["account"].casefold()
    credits = {
        "LICENSE": f"Copyright (c) 2026 {account}",
    }
    for file in root.rglob("*"):
        if not file.is_file():
            continue
        name = file.relative_to(root).as_posix()
        hits, _, _ = scan_bytes(file, needles, portable=portable)
        if hits == ["account (utf-8): 1 occurrence(s)"] and name in credits:
            if credits[name] in file.read_text(encoding="utf-8"):
                continue
        require(not hits, f"machine identifier in {name}")


def check_tool_inventory(skill: str, tools: set[str]) -> None:
    """Compare the Status bullet list with the bundled example's MCP catalog."""
    status = skill.partition("## Status\n")[2].split("\n## ", 1)[0]
    inventory = status.partition("\n- ")[2].split("\n\n", 1)[0]
    documented = set(re.findall(r"`([a-z][a-z0-9_]*)`", inventory))
    require(documented == tools,
            f"skill-only tools: {sorted(documented - tools)}, server-only tools: {sorted(tools - documented)}")


def smoke(root: Path, scratch: Path) -> None:
    """Use the shipped example and binaries with empty user data and no build tools on PATH."""
    env = isolated_env(scratch)
    env["PATH"] = str(Path(env["SYSTEMROOT"]) / "System32")
    for key in ("REDOT_BIN", "GODOT_BIN", "PYTHONPATH"):
        env.pop(key, None)
    project = root / "example"
    before = protocol_snapshot(project)
    other = shutil.copytree(project, scratch / "second project")
    catalog = scratch / "projects.json"
    catalog.write_text(json.dumps({"other": other.name, "missing": "missing"}), encoding="utf-8")
    version = subprocess.check_output([root / "rah.exe", "version"], env=env, timeout=15, text=True).strip()
    cmd = [str(root / "rah.exe"), "serve", "--project", str(project), "--redot", str(root / build.EDITOR_EXE),
           "--session", "example", "--startup-timeout", "120", "--call-timeout", "90",
           "--projects", str(catalog), "--fresh"]
    client = MCPClient(cmd, env)

    def call(name, **args):
        reply = client.request("tools/call", {"name": name, "arguments": args})
        result = reply.get("result", {})
        require(not result.get("isError") and "structuredContent" in result, "package call failed: " + name)
        return result["structuredContent"]

    try:
        require("result" in initialize(client), "package initialization failed")
        tools = {t["name"] for t in client.request("tools/list")["result"]["tools"]}
        check_tool_inventory((root / "skill/SKILL.md").read_text(encoding="utf-8"), tools)
        require({"guide", "game_run", "handoff_status", "addons_adapter_verify", "project_switch",
                 "project_snapshot", "project_materialize", "project_package", "artifact_collect",
                 "scene_build", "resource_create_many", "settings_set_many"} <= tools, "missing tools")
        info = call("host_info")
        require(info["tool_count"] == len(tools) and info["project_alias"] == "initial"
                and set(info["projects"]) == {"initial", "other", "missing"}, "wrong project catalog")
        require(info["build_id"] == json.loads((root / "build.json").read_bytes())["module"]
                and info["upgrade_ready"] is True, "wrong running module or unsafe initial state")
        require(info["ready"] and info["session"] == "example" and info["project"]["name"] == "RAH Fixture Minimal"
                and info["redot"]["tag"] == build.REDOT_TAG and info["adapter_api"] == 1
                and info["patch_series"] == build.patch_series_hash()
                and version == f"rah {info['rah_version']} (Redot {build.REDOT_TAG.split('-')[1]})",
                "launcher and editor versions disagree")
        workspace = Path(info["project"]["path"]).resolve()
        require(workspace.is_relative_to(scratch.resolve()), "workspace outside isolated user data")
        require(call("guide", section="all")["text"].replace("\r\n", "\n") ==
                (root / "skill/guide.md").read_text(encoding="utf-8"), "stale guide")
        require(call("known_issues")["issues"] == json.loads((root / "known_issues.json").read_bytes())["issues"],
                "stale known issues")
        scene = call("project_info")["main_scene"]
        call("scene_read", path=scene)
        original = (workspace / "main.tscn").read_bytes()
        edit = call("node_set_property", scene=scene, node="Label", property="text", value="Ready", save=True)
        require(edit["value"] == "Ready" and b"Ready" in (workspace / "main.tscn").read_bytes(), "edit not saved")
        require(call("project_switch", project="initial")["pid"] == info["pid"], "active alias restarted editor")
        for target in ("../other", "missing"):
            failed = client.request("tools/call", {"name": "project_switch", "arguments": {"project": target}})
            require(("error" in failed or failed.get("result", {}).get("isError"))
                    and call("host_info")["pid"] == info["pid"], "failed switch disturbed current project")
        second = call("project_switch", project="other")
        require(second["ready"] and second["project_alias"] == "other" and second["pid"] != info["pid"]
                and second["project"]["path"] != info["project"]["path"] and second["session"] == "example"
                and second["paths"]["user_data"] != info["paths"]["user_data"], "second project not isolated")
        require(client.wait_for(lambda m: m.get("method") == "notifications/tools/list_changed", 5),
                "missing project tool refresh")
        label_args = dict(scene=scene, node="Label", property="text")
        require(call("node_get_property", **label_args)["value"] == "RAH fixture", "project edits leaked")
        call("node_set_property", **label_args, value="Unsaved", save=False)
        blocked = client.request("tools/call", {"name": "project_switch", "arguments": {"project": "initial"}})
        require(blocked.get("result", {}).get("isError") and "project_switch_blocked" in str(blocked)
                and call("host_info")["pid"] == second["pid"], "unsaved changes were not protected")
        call("scene_save", path=scene)
        resumed = call("project_switch", project="initial")
        require(resumed["project"]["path"] == info["project"]["path"]
                and call("node_get_property", **label_args)["value"] == "Ready", "saved edit lost on return")
        game = call("game_run", duration=1, timeout=30, probes=[{"path": "Label:text", "at": [0.5]}])
        require(game["ended_by"] == "duration" and game["exit_code"] == 0 and game["errors"] == [], "playtest failed")
        require(any(row["values"].get("Label:text") == "Ready" for row in game["probes"]),
                "playtest did not observe the saved label")
        call("transaction_revert", id=edit["transaction"]["id"])
        label = call("node_get_property", scene=scene, node="Label", property="text")
        require(label["value"] == "RAH fixture" and (workspace / "main.tscn").read_bytes() == original, "revert failed")
    finally:
        code = client.close()
    require(code == 0 and protocol_snapshot(project) == protocol_snapshot(other) == before,
            "launcher exit or source integrity failed")
    for folder, count in ((workspace, 2), (Path(second["project"]["path"]), 1)):
        logs = folder.parent / "logs"
        starts = re.findall(r"sandbox generation \d+ started \((sandbox-\d+\.log)\)",
                            (logs / "launcher.log").read_text(encoding="utf-8"))
        require(starts == [f"sandbox-{n}.log" for n in range(1, count + 1)]
                and all((logs / name).stat().st_size for name in starts), "sandbox log recorded under the wrong project")
    print(f"{version}, {len(tools)} tools, offline manual, edit, switch, playtest, revert and source checks passed")


def publish_channel(root: Path, files: dict[str, str], channel: Path) -> str:
    """Publish the exact smoke-tested bytes. Never discover releases by directory date."""
    require(not channel.is_relative_to(REPO) and not channel.is_relative_to(root)
            and not root.is_relative_to(channel), "use a separate channel directory")
    versions = channel / "versions"
    versions.mkdir(parents=True, exist_ok=True)
    require(versions.resolve() == versions, "linked channel directory")
    pointer = channel / "channel.json"
    key = rah_channel.fingerprint(files)
    old = json.loads(pointer.read_bytes()) if pointer.exists() else {}
    target = versions / key
    if not target.exists():
        staging = versions / ("stage-" + uuid.uuid4().hex)
        try:
            shutil.copytree(root, staging)
            require(rah_channel.inventory(staging) == files, "release changed after verification")
            staging.rename(target)
        finally:
            if staging.exists():
                shutil.rmtree(staging)
    rah_channel.release(channel, key)

    def replace(path, data):
        temp = channel / (uuid.uuid4().hex + ".tmp")
        try:
            with temp.open("xb") as stream:
                stream.write(data)
            temp.replace(path)
        finally:
            temp.unlink(missing_ok=True)

    # Keep the supervisor and the example project at stable locations. The
    # launcher keys a session's saved workspace by the original project path.
    example = channel / "example"
    if not example.exists():
        shutil.copytree(target / "example", example)
    replace(channel / "rah_channel.py", (target / "tools/rah_channel.py").read_bytes())
    if old.get("current") != key:
        previous = old.get("current")
        if previous:
            try:
                rah_channel.release(channel, previous)
            except rah_channel.FAILURES:
                previous = old.get("previous")
        replace(pointer, json.dumps({"current": key, "previous": previous}).encode())
    return key


def package(cfg, output: Path, channel: Path | None = None) -> None:
    require(not output.exists() and not output.is_relative_to(REPO), "choose a new folder outside the repository")
    files = payload(cfg.work)
    if cfg.portable:
        require(not set(files).intersection(build.DEPENDENCY_DLLS),
                "portable build contains SDK libraries, use a fresh work folder")
    require(all(p.is_file() and not p.is_symlink() for p in files.values()), "missing or linked package input")
    # A private TemporaryDirectory ACL would follow the published directory
    # on Windows and prevent workspace clients from reading the installation.
    staging = output.parent / ("rah package " + uuid.uuid4().hex)
    staging.mkdir()
    try:
        archive = staging / f"rah-{build.REDOT_TAG}-windows-x86_64.zip"
        with zipfile.ZipFile(archive, "x", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as bundle:
            for name, source in sorted(files.items()):
                bundle.write(source, "rah/" + name)
        with zipfile.ZipFile(archive) as bundle:
            require(bundle.namelist() == ["rah/" + name for name in sorted(files)], "unexpected archive contents")
            bundle.extractall(staging)
        root = staging / "rah"
        check_build(root, cfg.work / "src")
        check_files(root, cfg.work, portable=cfg.portable)
        original = installed_files(root)
        require(gate_lock(cfg), "could not acquire the editor gate lock")
        with tempfile.TemporaryDirectory(dir=staging) as tmp:
            smoke(root, Path(tmp))
        require(installed_files(root) == original, "installed files changed during the smoke test")
        with archive.open("rb") as stream:
            digest = hashlib.file_digest(stream, "sha256").hexdigest()
        archive.with_suffix(".zip.sha256").write_text(f"{digest}  {archive.name}\n", encoding="ascii")
        staging.rename(output)
    except BaseException as error:
        try:
            shutil.rmtree(staging)
        except OSError:
            error.add_note("Could not remove the package staging directory.")
        raise
    print(f"Verified {len(files)} files. SHA-256 {digest}")
    if channel is not None:
        print("Published local release", publish_channel(output / "rah", original, channel))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--config", type=Path, default=REPO / "tools/build.local.ini")
    updates = parser.add_mutually_exclusive_group()
    updates.add_argument("--channel", type=Path, help="publish to this trusted channel after verification")
    updates.add_argument("--no-channel", action="store_true", help="make a standalone package without publishing")
    args = parser.parse_args()
    cfg = build.Config(args.config)
    configured = cfg.get("paths", "channel", "")
    channel = args.channel or (args.config.resolve().parent / configured if configured else None)
    package(cfg, args.output.resolve(), channel.resolve() if channel and not args.no_channel else None)
