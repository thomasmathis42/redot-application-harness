"""System gates: isolation, restart, unit doctests and shipped-binary path scanning."""

from __future__ import annotations

from pathlib import Path
import hashlib
import json
import os
import re
import stat
import subprocess
import time

import rah_build  # noqa: E402

from .assets import textured_glb
from .common import CONSOLE_EXE, EDITOR_EXE, REPO, canonical, fresh_fixture, initialize, inside, isolated_env, problem_lines, record, run_bounded, start_client


def file_state(path: Path):
    try:
        st = path.stat()
        digest = None
        if stat.S_ISREG(st.st_mode) and st.st_size < 50 * 1024 * 1024:
            with path.open("rb") as f:
                digest = hashlib.file_digest(f, "sha256").hexdigest()
        return (st.st_mode, st.st_size, st.st_mtime_ns, digest)
    except FileNotFoundError:
        return None
    except OSError:
        raise RuntimeError("inconclusive: user-data file could not be read") from None


def snapshot(folder: Path) -> dict:
    snap = {}
    def inaccessible(error):
        raise RuntimeError("inconclusive: user-data snapshot could not be read") from None
    # No probes, writes or cleanup in these folders. Do not follow directory links.
    try:
        folder.stat()
    except FileNotFoundError:
        return snap
    except OSError:
        inaccessible(None)
    for root, dirs, files in os.walk(folder, onerror=inaccessible, followlinks=False):
        for name in dirs + files:
            path = Path(root) / name
            state = file_state(path)
            if state is None:
                raise RuntimeError("inconclusive: user-data changed during snapshot")
            snap[str(path.relative_to(folder))] = state
    return snap


def effective_path_problems(infos: list[dict], roots: list[Path], ports: list[int | None]) -> list[str]:
    problems = []
    for i, info in enumerate(infos):
        paths = info.get("paths")
        if not isinstance(paths, dict):
            problems.append("host_info has no paths")
            continue
        for key in ("user_data", "config", "data", "cache", "temp"):
            value = paths.get(key)
            if not isinstance(value, str) or not inside(value, roots[i]):
                problems.append(f"session {i + 1}: effective {key} is outside its own session folder")
            if len(infos) == 2:
                other = infos[1 - i].get("paths", {})
                if isinstance(other, dict) and value and canonical(value) == canonical(other.get(key, "")):
                    problems.append(f"sessions share effective {key}")
        if ports[i] is None or info.get("debugger_port") != ports[i]:
            problems.append(f"session {i + 1}: effective debugger port differs from settings")
    return problems


def gate_isolation(cfg: rah_build.Config, tmp: Path) -> None:
    """Two sandboxes on one project must not share anything, and must not touch the
    person's own user data.

    Other editors may be running on this machine and writing to the person's user data
    for their own projects, so the gate judges only what a sandbox could have caused:
    - the fixture gets a unique project name, and nothing with that name may appear in the
      person's user data unless pre-existing and unchanged;
    - the person's editor settings and project list must not change;
    - each sandbox must have its own process, workspace, settings file and debugger port.
    Other changes are counted and reported, not failed."""
    unique = "RAH Isolation " + os.urandom(4).hex()
    project = fresh_fixture(tmp, "iso-project")
    pg = project / "project.godot"
    pg.write_text(pg.read_text(encoding="utf-8").replace('config/name="RAH Fixture Minimal"', f'config/name="{unique}"'), encoding="utf-8")
    real_roots = [Path(os.environ["APPDATA"]) / "redot", Path(os.environ["LOCALAPPDATA"]) / "redot"]
    watched = [real_roots[0] / "editor_settings-26.3.tres", real_roots[0] / "projects.cfg"]
    before = [snapshot(r) for r in real_roots]
    watched_before = [file_state(f) for f in watched]
    data_root = tmp / "iso-data"
    problems = []
    clients = []
    infos = []
    try:
        for sid in ("gate-iso-a", "gate-iso-b"):
            clients.append(start_client(cfg, project, data_root, sid))
        for c in clients:
            initialize(c)
        for c in clients:
            r = c.request("tools/call", {"name": "host_info", "arguments": {}}, timeout=900)
            infos.append(r.get("result", {}).get("structuredContent", {}))
    except Exception as e:  # noqa: BLE001
        problems.append(str(e) if isinstance(e, RuntimeError) else "inconclusive: gate operation failed")
    finally:
        for c in clients:
            try:
                code = c.close()
                if code != 0:
                    problems.append(f"isolation shutdown exit code {code}")
            except Exception:
                problems.append("isolation shutdown cleanup failed")
    if len(infos) == 2:
        if infos[0].get("pid") == infos[1].get("pid"):
            problems.append("both sessions reached the same process")
        project_paths = [i.get("project", {}).get("path", "") for i in infos]
        if canonical(project_paths[0]) == canonical(project_paths[1]):
            problems.append("both sessions share a workspace")
        for value in project_paths:
            if canonical(project) == canonical(value):
                problems.append("a sandbox works on the project itself")
    ports = []
    session_roots = []
    for sid in ("gate-iso-a", "gate-iso-b"):
        hits = list(data_root.glob(f"workspaces/*/{sid}/user/appdata/redot/editor_settings-*.tres"))
        if len(hits) != 1:
            problems.append(f"{sid}: expected one isolated editor settings file")
            ports.append(None)
            session_roots.append(data_root / "missing-session")
            continue
        session_root = hits[0].parents[3]
        session_roots.append(session_root)
        m = re.search(r"remote_port = (\d+)", hits[0].read_text(encoding="utf-8"))
        ports.append(int(m.group(1)) if m else None)
        if not (hits[0].parent / "app_userdata" / unique).is_dir():
            problems.append(f"{sid}: the fixture's user:// isn't in the sandbox's own user data")
    if len(infos) == 2:
        problems.extend(effective_path_problems(infos, session_roots, ports))
        for info, root in zip(infos, session_roots):
            if not inside(info.get("project", {}).get("path", ""), root):
                problems.append("a sandbox workspace is outside its own session folder")
    if len(ports) == 2 and ports[0] == ports[1]:
        problems.append("both sessions use the same debugger port")
    for f, b in zip(watched, watched_before):
        if file_state(f) != b:
            problems.append("a watched editor settings or project-list file changed")
    other_changes = 0
    for root, b in zip(real_roots, before):
        a = snapshot(root)
        for rel in set(a) ^ set(b) | {k for k in a if k in b and a[k] != b[k]}:
            if unique in rel or "gate-iso" in rel:
                problems.append("sandbox fixture data changed in personal editor folders")
            else:
                other_changes += 1
    detail = f"separate processes, workspaces and debugger ports {ports}; nothing leaked into the person's user data"
    if other_changes:
        detail += f" ({other_changes} unrelated change(s) by other editors ignored)"
    record("isolation", not problems, "; ".join(problems[:5]) if problems else detail)

ABSOLUTE_PATH = re.compile(r"(?<![a-z0-9_])[a-z]:[\\/][a-z0-9_. ~{}()@%+\\/-]+", re.IGNORECASE)


def restart_log_problems(cfg: rah_build.Config, project: Path, data_root: Path) -> list[str]:
    """A new launcher process on the same session adds its editor log after the highest
    numbered one, whatever its own sandbox generation, and leaves the earlier logs alone."""
    folders = list(data_root.glob("workspaces/*/gate-restart/logs"))
    if len(folders) != 1:
        return ["expected one session log folder"]
    logs = folders[0]
    # The killed sandbox and its replacement. The gap up to 10 distinguishes numeric
    # ordering from lexical ordering, counting entries or taking the first free number.
    if {p.name for p in logs.glob("sandbox-*.log")} != {"sandbox-1.log", "sandbox-2.log"}:
        return ["the first launcher did not number its sandbox logs 1 and 2"]
    sentinel = data_root / "keep"
    sentinel.write_bytes(b"sentinel\n")
    (logs / "SANDBOX-010.log").hardlink_to(sentinel)
    (logs / "sandbox-99-old.log").write_bytes(b"unrelated\n")
    before = {p.name: p.read_bytes() for p in logs.glob("sandbox-*.log")}
    c = start_client(cfg, project, data_root, "gate-restart")
    try:
        initialize(c)
        info = c.request("tools/call", {"name": "host_info", "arguments": {}}, timeout=900)
        if not info.get("result", {}).get("structuredContent", {}).get("pid"):
            raise RuntimeError("the reopened session returned no pid")
    finally:
        code = c.close()
    problems = [] if code == 0 else [f"reopened launcher exit code {code}"]
    after = {p.name: p.read_bytes() for p in logs.glob("sandbox-*.log")}
    if sentinel.read_bytes() != b"sentinel\n" or not (logs / "SANDBOX-010.log").samefile(sentinel):
        problems.append("the numbered hard link was replaced or changed")
    changed = sorted(name for name, data in before.items() if after.get(name) != data)
    if changed:
        problems.append("a new launcher process changed earlier logs: " + ", ".join(changed))
    added = sorted(set(after) - set(before))
    if added != ["sandbox-11.log"]:
        problems.append(f"expected only sandbox-11.log to be added, got {added}")
    elif not after["sandbox-11.log"]:
        problems.append("the reopened session's sandbox log is empty")
    return problems


def gate_restart(cfg: rah_build.Config, tmp: Path) -> None:
    """The launcher restarts a sandbox that dies mid-session (design, section 5): the
    client is told, the session keeps working on the same workspace, and the replayed
    initialize never reaches the client."""
    from .gpu import gpu_make_junction
    from .playtest import playtest_job_pids

    from .addons import addons_call
    from .assets import stage_upload

    project = fresh_fixture(tmp, "restart-project", "playtest")
    problems = []
    c = start_client(cfg, project, tmp / "restart-data", "gate-restart")
    try:
        initialize(c)
        first = c.request("tools/call", {"name": "host_info", "arguments": {}}, timeout=900)
        info1 = first.get("result", {}).get("structuredContent", {})
        pid1 = info1.get("pid")
        if not pid1:
            raise RuntimeError("host_info returned no pid")
        state = Path(info1["project"]["path"]).parent / "state"
        if not inside(state, tmp) or playtest_job_pids(c) != {pid1, c.proc.pid}:
            raise RuntimeError("unexpected restart fixture or process")
        # Neither an unrelated directory nor a junction target belongs to the job.
        sentinel = state / ("game-" + "a" * 32)
        sentinel.mkdir()
        (sentinel / "keep").write_bytes(b"keep")
        continuation = stage_upload(c)
        c.send("tools/call", {"name": "game_run", "arguments": {
            "duration": 45, "instances": ["a", "b", "c", "d"], "network": {"host": "a"}}})
        deadline = time.monotonic() + 20
        while len(playtest_job_pids(c)) < 6 and time.monotonic() < deadline:
            time.sleep(0.1)
        copies = list(state.glob("players-*/game-*"))
        if len(copies) != 4 or len(playtest_job_pids(c)) != 6 or pid1 not in playtest_job_pids(c):
            raise RuntimeError("four private players did not start")
        gpu_make_junction(copies[0] / "outside", sentinel)
        subprocess.run(["taskkill", "/PID", str(pid1), "/F"], capture_output=True, check=True, timeout=30)
        note = c.wait_for(lambda m: m.get("method") == "notifications/message", 300)
        if not note:
            problems.append("no restart notification")
        second = c.request("tools/call", {"name": "host_info", "arguments": {}}, timeout=900)
        info2 = second.get("result", {}).get("structuredContent", {})
        if not info2.get("pid") or info2.get("pid") == pid1:
            problems.append(f"no new sandbox after the kill: {json.dumps(second)[:200]}")
        if info2.get("project", {}).get("path") != info1.get("project", {}).get("path"):
            problems.append("the restarted sandbox uses a different workspace")
        if info2.get("session") != "gate-restart":
            problems.append("the restarted sandbox lost the session id")
        addons_call(c, "asset_import_chunk", continuation, error="conflict")
        if copies[0].parent.exists() or playtest_job_pids(c) != {info2.get("pid"), c.proc.pid}:
            problems.append("old player processes or private copies survived restart")
        if (sentinel / "keep").read_bytes() != b"keep":
            problems.append("restart cleanup changed unrelated files")
        stray = c.wait_for(lambda m: isinstance(m.get("id"), str) and m["id"].startswith("rah-replay"), 3)
        if stray:
            problems.append("the replayed initialize's response reached the client")
    except Exception as e:  # noqa: BLE001
        problems.append(str(e))
    code = c.close()
    if code != 0:
        problems.append(f"launcher exit code {code}")
    try:
        problems.extend(restart_log_problems(cfg, project, tmp / "restart-data"))
    except Exception as e:  # noqa: BLE001
        problems.append(str(e))
    record("restart", not problems, "; ".join(problems[:5]) if problems else
           "killed sandbox replaced; four players drained and removed; junction target preserved; replay hidden; "
           "earlier sandbox logs kept across launcher processes")


def check_editor_3d(exe: Path, work: Path) -> list[str]:
    """Exercise collision persistence and the native editor plugins in a disposable project."""
    project = fresh_fixture(work, "3d-project", "editor_3d")
    (project / "ship.glb").write_bytes(textured_glb())
    (project / "root.gd").write_text("extends RefCounted\n", encoding="utf-8")
    scripts = project / "scripts"
    scripts.mkdir()
    with (project / "project.godot").open("a", encoding="utf-8") as settings:
        settings.write('\n[autoload]\nBrushKit="*res://scripts/kit.gd"\nBrushRack="*res://scripts/rack.gd"\n')
    (scripts / "kit.gd").write_text(
        'extends Node\nconst SWATCH := preload("swatch.gd")\nclass Surface extends MeshInstance3D:'
        '\n    pass\n', encoding="utf-8")
    (scripts / "swatch.gd").write_text("extends RefCounted\n", encoding="utf-8")
    (scripts / "rack.gd").write_text('extends Node\nconst SPARE := preload("root.gd")\n', encoding="utf-8")
    (scripts / "surface.gd").write_text("class_name BrushSurface\nextends BrushKit.Surface\n", encoding="utf-8")
    (scripts / "base.gd").write_text('extends BrushSurface\nconst CHECK := preload(\n    "../collision.gd"\n)\n', encoding="utf-8")
    (scripts / "ink.gd").write_text("trait_name Ink\nextends MeshInstance3D\n", encoding="utf-8")
    (scripts / "nib.gd").write_text("trait_name BrushNib\nextends MeshInstance3D\n", encoding="utf-8")
    (scripts / "stroke.gd").write_text(
        'trait_name Stroke\nextends MeshInstance3D\nconst TIP := preload("tip.gd")\n', encoding="utf-8")
    (scripts / "tip.gd").write_text("extends RefCounted\n", encoding="utf-8")
    (scripts / "root.gd").write_text("class_name BrushSpare\nextends RefCounted\n", encoding="utf-8")
    (scripts / "palette.gd").write_text('extends RefCounted\nconst DYE := preload("dye.gd")\n', encoding="utf-8")
    (scripts / "dye.gd").write_text("extends RefCounted\n", encoding="utf-8")
    (scripts / "brush.gd").write_text(
        'extends "base.gd"\nuses "ink.gd", BrushNib, "stroke.gd"\nfunc fetch() -> Resource:'
        '\n    return load("root.gd")\nfunc request_palette() -> Error:'
        '\n    return ResourceLoader.load_threaded_request(\n        "scripts/palette.gd", "Script")\n', encoding="utf-8")
    env = isolated_env(work / "3d-user")
    env["RAH_3D_TEST"] = "1"
    cmd = [str(exe), "--headless", "--audio-driver", "Dummy", "--language", "en", "--path", str(project)]
    problems = []
    for name, marker, args in (
        ("E1", "RAH collision checks passed", ["--script", "res://collision.gd", "--quit-after", "5"]),
        ("E2/E8/live watch", "RAH 3D editor checks passed", ["--editor", "--quit-after", "300"]),
    ):
        code, output = run_bounded(cmd + args, project, env, 90)
        diagnostics = problem_lines(output)
        if code or marker not in output.splitlines() or diagnostics:
            problems.append(f"{name} exit {code}: " + (diagnostics[0] if diagnostics else "missing completion marker"))
    return problems


def gate_unit(cfg: rah_build.Config, tmp: Path) -> None:
    """RAH's doctest suite and 3D editor checks, run in the RAH editor binary."""
    exe = cfg.work / "rah" / CONSOLE_EXE
    work = tmp / "unit"
    work.mkdir(parents=True, exist_ok=True)
    code, out = run_bounded([str(exe), "--headless", "--audio-driver", "Dummy", "--quit-after", "2", "--test", "--test-case=*[RAH]*"], work, isolated_env(work / "user"), 600)
    m = re.search(r"test cases:\s*(\d+)\s*\|\s*(\d+) passed\s*\|\s*(\d+) failed", out)
    a = re.search(r"assertions:\s*(\d+)\s*\|\s*(\d+) passed\s*\|\s*(\d+) failed", out)
    if not m:
        record("unit", False, f"exit {code}; no doctest summary")
        return
    total, passed, failed = (int(x) for x in m.groups())
    ok = code == 0 and failed == 0 and total > 0
    detail = f"{passed}/{total} test cases passed"
    if a:
        detail += f", {a.group(2)}/{a.group(1)} assertions"
    if not ok:
        record("unit", False, f"exit {code}; {detail}; {failed} failed")
        return
    problems = check_editor_3d(exe, work)
    record("unit", not problems, detail + "; " + ("; ".join(problems) if problems else
           "3D collision persistence, MeshLibrary import/update, occluder bake and live dependency checks passed"))


# Vendor binaries may contain build paths unrelated to the current machine.
# Check normalized strings, including both byte alignments for wide characters.
BUILD_PATH = re.compile(
    r"(?<![a-z0-9_])(?:[a-z]:/(?!/)|/(?:users|home|mnt|builds|runner)/)[\w. @()+~-]{1,255}/[a-z0-9_.-]"
    r"|(?<![a-z0-9_])[a-z]:/[\w. @()+~-]{1,255}\.(?:pdb|obj|lib|cpp|dll|exe)\b"
)


def scan_bytes(path: Path, needles: dict[str, str], *, portable: bool = False) -> tuple[list[str], int, list[str]]:
    data = path.read_bytes()
    hits = []
    count = 0
    samples = []
    # UTF-16 strings can start at either byte alignment in binary sections.
    texts = [("utf-8", data.decode("utf-8", "replace")),
             ("utf-16-le", data.decode("utf-16-le", "replace")),
             ("utf-16-le", data[1:].decode("utf-16-le", "replace"))]
    for enc, text in texts:
        normal = text.replace("\\", "/").casefold()
        if portable and BUILD_PATH.search(normal):
            hits.append(f"absolute build path ({enc})")
        for label, needle in needles.items():
            if needle:
                matches = normal.count(needle.replace("\\", "/").casefold())
                if matches:
                    hits.append(f"{label} ({enc}): {matches} occurrence(s)")
        for match in ABSOLUTE_PATH.finditer(text):
            count += 1
            value = match.group().replace("\\", "/")
            if any(n and n.replace("\\", "/").casefold() in value.casefold()
                   for n in needles.values()):
                samples.append("<specific machine path>")
            else:
                parts = value.split("/")[1:]
                # Keep third-party suffixes reviewable; discard the drive and root folder.
                samples.append("<drive>/<folder>" + ("/" + "/".join(parts[1:]) if len(parts) > 1 else ""))
    return sorted(set(hits)), count, sorted(set(samples))[:3]


def gate_paths(cfg: rah_build.Config) -> None:
    needles = {"work folder": str(cfg.work), "repository folder": str(REPO),
               "user profile": os.environ.get("USERPROFILE") or str(Path.home()),
               "user name": os.environ.get("USERNAME", "")}
    hits = []
    generic_count = 0
    samples = []
    out = cfg.work / "rah"
    files = sorted(f for f in out.rglob("*") if f.is_file())
    if not files:
        hits.append("no output files")
    for required in (EDITOR_EXE, CONSOLE_EXE, "rah.exe"):
        if not (out / required).is_file():
            hits.append("required executable missing")
    for index, f in enumerate(files, 1):
        specific, count, shapes = scan_bytes(f, needles)
        hits.extend(f"artifact {index}: {h}" for h in specific)
        generic_count += count
        samples.extend(shapes)
    detail = "; ".join(hits[:6]) if hits else f"{len(files)} output file(s): no specific machine identifiers"
    detail += f"; general absolute-path occurrences: {generic_count} (human review only)"
    if samples:
        detail += "; neutralised samples: " + ", ".join(sorted(set(samples))[:3])
    record("paths", not hits, detail)
