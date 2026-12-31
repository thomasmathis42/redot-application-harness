"""Release-parity gate: in-process export and official template runs."""

from __future__ import annotations

from ctypes import wintypes
from pathlib import Path
import contextlib
import ctypes
import hashlib
import json
import math
import os
import re
import secrets
import shutil
import struct
import time
import zipfile

import rah_build  # noqa: E402

from .common import REPO, initialize, record, start_client
from .protocol import protocol_error_details, protocol_snapshot
from .addons import AddonsFailure, addons_call, addons_require
from .assets import animated_glb, solid_png, textured_glb, upload_asset
from .audio_exit import audio_exit_clean, audio_exit_files, audio_exit_orphan
from .gpu import gpu_make_junction, gpu_remove_junction
from .template_timing import check_template_timing

PARITY_PRESET = "Windows Desktop"

PARITY_SIGNED = "Windows Signed"

PARITY_AUTO_SIGN = "Windows Auto Sign"

PARITY_CUSTOM = "Windows Custom"

PARITY_NONCE = re.compile(r"RAH_FIXTURE_NONCE ([0-9a-f]{16})")

PARITY_ENV = re.compile(r"RAH_FIXTURE_ENV leaked=(true|false)")

PARITY_ARGS = re.compile(r"RAH_FIXTURE_ARGS ([0-9a-f,]*)")

PARITY_RUN_FOLDER = re.compile(r"export-[0-9]+-[0-9]+-[0-9a-f]{16}")

PARITY_EXIT = {"win": 10, "loss": 11}

PARITY_OUTCOME = re.compile(r"RAH_FIXTURE_OUTCOME (win|loss) frame=(\d+)")

PARITY_AUTOPLAY = re.compile(r"RAH_FIXTURE_AUTOPLAY rah_classes=(true|false)")

PARITY_SIGNED_PRESET = """
[preset.1]

name="Windows Signed"
platform="Windows Desktop"
runnable=false
dedicated_server=false
custom_features=""
export_filter="all_resources"
include_filter=""
exclude_filter=""
export_path=""
encryption_include_filters=""
encryption_exclude_filters=""
encrypt_pck=false
encrypt_directory=false

[preset.1.options]

custom_template/debug=""
custom_template/release=""
binary_format/embed_pck=false
binary_format/architecture="x86_64"
texture_format/s3tc_bptc=true
texture_format/etc2_astc=false
codesign/enable=true
codesign/identity_type=1
codesign/identity=""
application/modify_resources=false
"""

# Automatic certificate selection needs no option data, so the preflight lets it through.
PARITY_AUTO_SIGN_PRESET = (PARITY_SIGNED_PRESET.replace("preset.1", "preset.2").replace(PARITY_SIGNED, PARITY_AUTO_SIGN)
                           .replace("codesign/identity_type=1", "codesign/identity_type=0"))


def parity_custom_preset(template: str) -> str:
    """An unsigned preset that names a custom release template."""
    return (PARITY_SIGNED_PRESET.replace("preset.1", "preset.3").replace(PARITY_SIGNED, PARITY_CUSTOM)
            .replace("codesign/enable=true", "codesign/enable=false")
            .replace('custom_template/release=""', f'custom_template/release="{template}"'))


def parity_log_facts(log) -> dict:
    """The fixture's outcome and engine facts, from a run's captured output lines."""
    # A data-mode run captures output in chunks that can hold several lines.
    lines = [line.rstrip("\r") for entry in log if isinstance(entry, str) for line in entry.split("\n")]
    outcomes = [m for m in (PARITY_OUTCOME.fullmatch(line) for line in lines) if m]
    modes = [m for m in (PARITY_AUTOPLAY.fullmatch(line) for line in lines) if m]
    nonces = [m.group(1) for m in (PARITY_NONCE.fullmatch(line) for line in lines) if m]
    leaks = [m.group(1) == "true" for m in (PARITY_ENV.fullmatch(line) for line in lines) if m]
    return {"outcome": [(m.group(1), int(m.group(2))) for m in outcomes],
            "rah_classes": [m.group(1) == "true" for m in modes],
            "started": lines.count("RAH_FIXTURE_START"),
            "nonce": nonces, "leaked": leaks}


def parity_fresh_problems(template: dict, nonce: str, runs: Path, seen: set[str]) -> list[str]:
    """A template run owns a new run folder, its log carries this call's nonce and the sandbox
    environment did not reach the game."""
    problems = []
    export = template.get("export", {}) if isinstance(template.get("export"), dict) else {}
    folder = Path(export.get("output_dir", ""))
    if not PARITY_RUN_FOLDER.fullmatch(folder.name):
        problems.append("run folder name is not unique and unpredictable")
    try:
        if folder.parent.resolve() != runs.resolve():
            problems.append("run folder is not under the sandbox runs folder")
    except OSError:
        problems.append("run folder is not under the sandbox runs folder")
    if folder.name in seen:
        problems.append("a run folder was reused")
    seen.add(folder.name)
    facts = parity_log_facts(template.get("log", []))
    if facts["nonce"] != [nonce]:
        problems.append("template log lacks this run's nonce, or has another")
    if facts["leaked"] != [False]:
        problems.append("sandbox environment reached the template run")
    return problems


def parity_log_bound_problems(run: dict, elapsed: float) -> list[str]:
    """A run whose log is over 100 MB returns a capped, truncated result promptly."""
    problems = []
    if run.get("log_bytes", 0) <= 100_000_000:
        problems.append("spam log is smaller than 100 MB")
    if run.get("truncated") is not True:
        problems.append("a huge log was not reported as truncated")
    if len(run.get("log", [])) > 2000 or any(len(line) > 16384 for line in run.get("log", []) if isinstance(line, str)):
        problems.append("log lines exceed the caps")
    if len(parity_log_facts(run.get("log", []))["outcome"]) != 1:
        problems.append("the tail of a huge log lost the outcome")
    if elapsed - run.get("seconds", 0) > 30:
        problems.append("reading a huge log took too long")
    return problems


def process_peak_memory(pid: int) -> int:
    """Peak working set of a process in bytes."""
    class Counters(ctypes.Structure):
        _fields_ = [("cb", wintypes.DWORD), ("PageFaultCount", wintypes.DWORD),
                    ("PeakWorkingSetSize", ctypes.c_size_t), ("WorkingSetSize", ctypes.c_size_t),
                    ("QuotaPeakPagedPoolUsage", ctypes.c_size_t), ("QuotaPagedPoolUsage", ctypes.c_size_t),
                    ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t), ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
                    ("PagefileUsage", ctypes.c_size_t), ("PeakPagefileUsage", ctypes.c_size_t)]

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    psapi = ctypes.WinDLL("psapi", use_last_error=True)
    kernel.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel.OpenProcess.restype = wintypes.HANDLE
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    psapi.GetProcessMemoryInfo.argtypes = [wintypes.HANDLE, ctypes.POINTER(Counters), wintypes.DWORD]
    handle = kernel.OpenProcess(0x1000 | 0x0400, False, int(pid))  # QUERY_LIMITED_INFORMATION | QUERY_INFORMATION
    if not handle:
        raise AddonsFailure("sandbox process memory unavailable")
    try:
        counters = Counters()
        counters.cb = ctypes.sizeof(counters)
        if not psapi.GetProcessMemoryInfo(handle, ctypes.byref(counters), counters.cb):
            raise AddonsFailure("sandbox process memory unavailable")
        return int(counters.PeakWorkingSetSize)
    finally:
        kernel.CloseHandle(handle)


def parity_export_problems(export: dict, workspace: Path) -> list[str]:
    """An export is clean: separate executable and pack, hashed, outside the workspace."""
    problems = []
    if export.get("errors") != [] or export.get("warnings") != []:
        problems.append("export reported errors or warnings")
    folder = Path(export.get("output_dir", ""))
    if not folder.is_absolute() or folder.resolve().is_relative_to(workspace.resolve()):
        problems.append("export folder is inside the workspace")
    files = export.get("files")
    if not isinstance(files, list) or not files:
        return problems + ["export listed no files"]
    names = {row.get("name"): row for row in files if isinstance(row, dict)}
    output = export.get("output", "")
    expected = {output, output.rsplit(".", 1)[0] + ".pck"}
    if not expected <= names.keys():
        problems.append("export lacks the executable or the separate pack")
    for row in names.values():
        path = Path(row.get("path", ""))
        try:
            inside_folder = path.resolve().is_relative_to(folder.resolve()) and path.is_file()
        except OSError:
            inside_folder = False
        if not inside_folder:
            problems.append("export file is outside the run folder")
        elif row.get("size") != path.stat().st_size or not row["size"]:
            problems.append("export file size differs")
        elif row.get("sha256") != hashlib.sha256(path.read_bytes()).hexdigest():
            problems.append("export file hash differs")
    return problems


def parity_compare(template: dict, data: dict) -> list[str]:
    """Exit code and logged outcome of the exported template match the data-mode run."""
    t_facts = parity_log_facts(template.get("log", []))
    d_facts = parity_log_facts(data.get("log", []))
    if len(t_facts["outcome"]) != 1 or len(d_facts["outcome"]) != 1:
        return ["a run did not log exactly one outcome"]
    problems = []
    kind, frame = t_facts["outcome"][0]
    if t_facts["outcome"] != d_facts["outcome"]:
        problems.append("logged outcome or frame differs")
    if kind != "win" or not 60 <= frame <= 120:
        problems.append("autoplay outcome is not the expected win")
    for label, run in (("template", template), ("data", data)):
        if run.get("ended_by") != "exited" or run.get("exit_code") != PARITY_EXIT[kind]:
            problems.append(f"{label} run exit differs from the fixture outcome")
        if run.get("errors") != []:
            problems.append(f"{label} run logged errors")
    if template.get("exit_code") != data.get("exit_code"):
        problems.append("exit codes differ")
    if template.get("warnings") != []:
        problems.append("template run produced warnings")
    if t_facts["rah_classes"] != [False] or d_facts["rah_classes"] != [True]:
        problems.append("RAH classes present in the template or absent in the playtest")
    if not t_facts["started"] or not d_facts["started"]:
        problems.append("fixture start missing")
    return problems


def parity_shutdown_problems(stderr: list[str], expected: int) -> list[str]:
    # A successful launcher exit alone does not guarantee a clean editor shutdown.
    exits = [line for line in stderr if "the sandbox exited on shutdown" in line]
    if len(exits) != expected or any(not line.endswith("(exit code 0)") for line in exits):
        return [f"expected {expected} clean sandbox shutdowns"]
    return []


def parity_sandbox_diagnostics(data_root: Path, stderr: list[str], launches: int | None = None) -> list[str]:
    """The RAH sandbox's complete editor logs, startup to shutdown, have no diagnostics.
    With `launches`, the data root's one session must also hold exactly that many logs, none of them empty."""
    logs = list(data_root.rglob("sandbox-*.log"))
    if not logs:
        return ["sandbox log missing"]
    outputs = {path: path.read_text(encoding="utf-8", errors="replace") for path in logs}
    problems = []
    if launches is not None:
        # Launchers that share a session number their logs onwards from 1. The cold verifier's
        # own workspace is nested deeper, under the session's TEMP, and is not counted.
        kept = list(data_root.glob("workspaces/*/*/logs/sandbox-*.log"))
        expected = [f"sandbox-{n}.log" for n in range(1, launches + 1)]
        if len({path.parent for path in kept}) != 1 or sorted(path.name for path in kept) != sorted(expected):
            problems.append(f"sandbox logs are not exactly 1 to {launches} in one session")
        if any(not outputs[path].strip() for path in kept):
            problems.append("sandbox log is empty")
    for output in [*outputs.values(), "\n".join(stderr)]:
        clean = re.sub(r"\x1b\[[0-9;:]*m", "", output)
        # Export progress can name resources such as warning.tres. Keep any trailing diagnostics.
        clean = re.sub(r"(?m)^\[ *\d+% \] savepack \| Storing File: res://[^\s:]+", "", clean)
        if re.search(r"\b(ERROR|WARNING|SCRIPT ERROR|SHADER ERROR)\b|Leaked instance|ObjectDB instances leaked", clean, re.IGNORECASE):
            return problems + ["sandbox session has errors or warnings"]
    return problems


def parity_refusals(cfg: rah_build.Config, tmp: Path, version: str) -> list[str]:
    """A sandbox without templates refuses specifically and writes nothing."""
    problems = []
    fixture = tmp / "parity-bare-fixture"
    shutil.copytree(REPO / "tests" / "fixtures" / "playtest", fixture)
    presets = fixture / "export_presets.cfg"
    presets.write_text(presets.read_text(encoding="utf-8") + PARITY_SIGNED_PRESET + PARITY_AUTO_SIGN_PRESET
                       + parity_custom_preset("custom_template.exe"), encoding="utf-8", newline="\n")
    client = None
    try:
        client = start_client(cfg, fixture, tmp / "parity-bare", "parity-bare", deny="network")
        initialize(client)
        listing = client.request("tools/list", timeout=900)["result"]["tools"]
        tools = {tool["name"]: tool for tool in listing}
        addons_require({"project_export", "game_run_template"} <= tools.keys(), "export tools missing from tools/list")
        for name in ("project_export", "game_run_template"):
            addons_require(tools[name].get("annotations", {}).get("readOnlyHint") is True, "export tool is not read-only")
        workspace = Path(addons_call(client, "host_info")["project"]["path"])
        before = protocol_snapshot(workspace)
        addons_call(client, "project_export", {"preset": "No Such Preset"}, error="unknown_preset", mentions=PARITY_PRESET)
        for path in ("../escape.exe", "/absolute.exe", "C" + ":/drive.exe", "a/../../b.exe", "a\\b.exe"):
            addons_call(client, "project_export", {"preset": PARITY_PRESET, "path": path}, error="path_escape")
        addons_call(client, "project_export", {"preset": PARITY_PRESET}, error="templates_missing", mentions="export_templates/" + version)
        addons_call(client, "project_export", {"preset": PARITY_PRESET, "debug": True}, error="templates_missing", mentions=version)
        addons_call(client, "project_export", {"preset": PARITY_SIGNED}, error="signing_required", mentions="codesign/identity")
        # Automatic certificate selection needs no option data: the preflight lets it through to the templates check.
        addons_call(client, "project_export", {"preset": PARITY_AUTO_SIGN}, error="templates_missing", mentions=version)
        addons_call(client, "game_run_template", {"preset": PARITY_SIGNED}, error="signing_required", mentions="codesign/identity")
        # A preset that names a custom template is never run as release parity.
        addons_call(client, "game_run_template", {"preset": PARITY_CUSTOM}, error="custom_template_refused", mentions="custom_template/release")
        addons_call(client, "game_run_template", {"preset": PARITY_PRESET}, error="templates_missing", mentions=version)
        addons_call(client, "game_run_template", {"preset": "No Such Preset"}, error="unknown_preset")
        addons_call(client, "game_run_template", {"instances": ["host", "guest"], "network": {"host": "host"}},
                    error="denied", mentions="network")
        addons_call(client, "game_run_template", {"movie": {"path": "frames.png"}}, error="movie_unsupported_headless", mentions="screenshots")
        addons_call(client, "game_run_template", {"preset": PARITY_PRESET, "movie": {"fps": 30}}, error="movie_unsupported_headless")
        addons_call(client, "game_run_template", {"preset": PARITY_PRESET, "user_args": ["a\nb"]}, error="bad_argument")
        addons_require(protocol_snapshot(workspace) == before, "a refused export changed project files")
        addons_require(client.close() == 0, "template-less sandbox shutdown failed")
        stderr, client = client.stderr, None
        problems.extend(parity_sandbox_diagnostics(tmp / "parity-bare", stderr))
    except Exception as error:
        problems.append(str(error) if isinstance(error, (AddonsFailure, RuntimeError, ValueError)) else "parity refusal checks failed")
    finally:
        if client is not None:
            try:
                if client.close() != 0:
                    problems.append("template-less sandbox shutdown failed")
            except Exception:
                problems.append("template-less sandbox cleanup failed")
    return problems


def parity_install_templates(client, supplied: tuple[Path, str]) -> tuple[Path, Path, Path]:
    """Install the verified templates into the sandbox session; returns workspace, state and runs."""
    import rah_templates

    info = addons_call(client, "host_info")
    workspace = Path(info["project"]["path"]).resolve()
    user_data = workspace.parent / "user" / "appdata"
    addons_require(user_data.is_dir(), "sandbox user data folder missing")
    installed = rah_templates.install(supplied[0], supplied[1], user_data)
    addons_require((installed / "windows_release_x86_64.exe").is_file(), "template installation failed")
    state = workspace.parent / "state"
    return workspace, state, state / "runs"


def parity_contained_runs(client, tmp: Path, state: Path) -> None:
    """A redirected runs folder receives nothing and refuses both tools."""
    runs = state / "runs"
    redirect = tmp / "parity-redirect"
    redirect.mkdir()
    moved = state / "runs-real"
    runs.rename(moved)
    gpu_make_junction(runs, redirect)
    try:
        addons_call(client, "project_export", {"preset": PARITY_PRESET}, error="containment", mentions="link")
        addons_call(client, "game_run_template", {"duration": 1, "timeout": 30}, error="containment", mentions="link")
        addons_require(not any(redirect.iterdir()), "an export was written through a redirected runs folder")
    finally:
        gpu_remove_junction(runs)
        if moved.exists() and not runs.exists():
            moved.rename(runs)
    addons_require(runs.is_dir(), "runs folder was not restored")


def parity_export_run(cfg: rah_build.Config, tmp: Path, supplied: tuple[Path, str]) -> list[str]:
    """Templates installed into the sandbox's user data: export cleanly, run, compare."""
    import rah_templates

    problems = []
    fixture = tmp / "parity-fixture"
    shutil.copytree(REPO / "tests" / "fixtures" / "playtest", fixture)
    # A custom template is a copy of the official release template at a path the gate chooses.
    custom_dir = tmp / "parity-custom-template"
    custom_dir.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(supplied[0]) as archive, archive.open("templates/windows_release_x86_64.exe") as source, \
            open(custom_dir / "windows_release_x86_64.exe", "wb") as out:
        shutil.copyfileobj(source, out)
    presets = fixture / "export_presets.cfg"
    presets.write_text(presets.read_text(encoding="utf-8") + PARITY_SIGNED_PRESET + PARITY_AUTO_SIGN_PRESET
                       + parity_custom_preset((custom_dir / "windows_release_x86_64.exe").as_posix()), encoding="utf-8", newline="\n")
    backslash = chr(92)
    quoting = ["plain", "two words", "trailing" + backslash, "two words" + backslash, "back" + backslash + "slash",
               "quote" + backslash + '"in', "say " + '"hi"', "double" + backslash + backslash, "C:" + backslash + "Dir With Space" + backslash,
               "end" + backslash + backslash + '"', "", "unicode " + chr(0xe9) + chr(0x65e5)]
    client = None
    try:
        # The probe variable stands for anything the sandbox environment holds; the game must not see it.
        client = start_client(cfg, fixture, tmp / "parity-run", "parity-run", env_overlay={"RAH_PARITY_PROBE": "sandbox-only"})
        initialize(client)
        info = addons_call(client, "host_info")
        workspace, state, runs = parity_install_templates(client, supplied)
        editor_pid = info["pid"]
        before = protocol_snapshot(workspace)
        runs_before = set(os.listdir(runs)) if runs.is_dir() else set()
        # The cold export includes viewport.tscn. Its Preview belongs to that
        # scene, never to the unrelated main tab.
        tabs = addons_call(client, "scene_list_open")["scenes"]
        addons_require(any(t["current"] and t["path"] == "res://main.tscn" for t in tabs), "main tab missing")
        first = addons_call(client, "project_export", {"preset": PARITY_PRESET})
        addons_require(addons_call(client, "scene_list_open")["scenes"] == tabs, "export changed editor tabs")
        problems.extend(parity_export_problems(first, workspace))
        addons_require(first.get("editor_errors") == [] and first.get("editor_warnings") == []
                       and not first.get("editor_diagnostics_truncated"), "unexpected editor export diagnostics")
        addons_require(first.get("platform") == PARITY_PRESET and first.get("debug") is False, "export identity differs")
        addons_require(first.get("template") == {"source": "official"}, "export did not report the official template")
        invariants = addons_call(client, "check_invariants", {"paths": ["res://viewport.tscn"]})
        addons_require(invariants["valid"] and addons_call(client, "scene_list_open")["scenes"] == tabs,
                       "viewport validation used or changed the active tab")
        second = addons_call(client, "project_export", {"preset": PARITY_PRESET, "path": "custom/Fixture.exe"})
        problems.extend(parity_export_problems(second, workspace))
        addons_require(second["output_dir"] != first["output_dir"], "exports share a run folder")
        addons_require({"custom/Fixture.exe", "custom/Fixture.pck"} <= {row["name"] for row in second["files"]}, "explicit output path differs")
        pack = {row["name"]: row["sha256"] for row in first["files"]}[first["output"].rsplit(".", 1)[0] + ".pck"]
        addons_require(pack == {row["name"]: row["sha256"] for row in second["files"]}["custom/Fixture.pck"], "repeat export packs differ")
        debug = addons_call(client, "project_export", {"preset": PARITY_PRESET, "debug": True})
        problems.extend(parity_export_problems(debug, workspace))
        sizes = [{row["name"]: row["size"] for row in export["files"]}[export["output"]] for export in (first, debug)]
        addons_require(debug.get("debug") is True and sizes[0] != sizes[1], "debug export did not use the debug template")
        addons_call(client, "project_export", {"preset": PARITY_PRESET, "path": "../escape.exe"}, error="path_escape")
        addons_call(client, "project_export", {"preset": "No Such Preset"}, error="unknown_preset")

        # Run folders are new, exclusively created and unpredictable.
        seen: set[str] = set()
        for export in (first, second, debug):
            folder = Path(export["output_dir"])
            addons_require(PARITY_RUN_FOLDER.fullmatch(folder.name) is not None and folder.parent.resolve() == runs.resolve(), "export run folder differs from the contract")
            addons_require(folder.name not in seen and folder.name not in runs_before, "an export reused a run folder")
            seen.add(folder.name)

        # A preset with a custom template exports with it, says so, and is refused for a parity run.
        custom = addons_call(client, "project_export", {"preset": PARITY_CUSTOM})
        problems.extend(parity_export_problems(custom, workspace))
        addons_require(custom.get("template") == {"source": "custom", "option": "custom_template/release"}, "custom template export did not say so")
        addons_call(client, "game_run_template", {"preset": PARITY_CUSTOM}, error="custom_template_refused", mentions="custom_template/release")
        addons_call(client, "game_run_template", {"preset": PARITY_SIGNED}, error="signing_required", mentions="codesign/identity")

        outcomes = []
        for _ in range(2):
            nonce = secrets.token_hex(8)
            template = addons_call(client, "game_run_template", {"duration": 5, "timeout": 120, "user_args": ["--rah-autoplay", "--rah-nonce=" + nonce]})
            data = addons_call(client, "game_run", {"duration": 5, "timeline": [{"t": 0, "call": "playtest_autoplay", "args": {}}]})
            problems.extend(parity_export_problems(template.get("export", {}), workspace))
            problems.extend(parity_compare(template, data))
            problems.extend(parity_fresh_problems(template, nonce, runs, seen))
            outcomes.append(parity_log_facts(template.get("log", []))["outcome"])
            folder = Path(template["export"]["output_dir"])
            addons_require(all((folder / "user" / name).is_dir() for name in ("appdata", "localappdata", "temp")), "isolated user data folders missing")
            addons_require(template.get("log_bytes", 0) > 0 and "truncated" not in template, "template run log accounting differs")
        addons_require(outcomes[0] == outcomes[1], "repeat template runs differ")
        # The probe is real: the sandbox's own game run inherits it, the exported game does not.
        addons_require(parity_log_facts(data.get("log", []))["leaked"] == [True], "environment probe did not reach the sandbox game run")

        # Arguments reach the exported game exactly as given, whatever backslashes and quotes they hold.
        args = addons_call(client, "game_run_template", {"duration": 5, "timeout": 120, "user_args": ["--rah-autoplay", "--rah-args"] + quoting})
        logged = [m.group(1) for m in (PARITY_ARGS.fullmatch(line) for line in args.get("log", [])) if m]
        addons_require(len(logged) == 1 and [bytes.fromhex(part).decode("utf-8") for part in logged[0].split(",")] == ["--rah-autoplay", "--rah-args"] + quoting,
                       "user arguments were altered on the way to the game")

        idle = addons_call(client, "game_run_template", {"duration": 5, "timeout": 120})
        addons_require(idle.get("ended_by") == "duration" and idle.get("exit_code") == 0 and idle.get("errors") == [], "idle template run did not reach its limit")
        addons_require(parity_log_facts(idle["log"])["outcome"] == [], "idle template run logged an outcome")
        addons_require(idle.get("scripted") is False, "ordinary template run used a driver")
        driven = addons_call(client, "game_run_template", {
            "duration": 1, "timeline": [{"t": 0.1, "action": "move_right"},
                                         {"t": 0.3, "action": "move_right", "pressed": False}],
            "probes": [{"path": "Player:position:x", "at": [0, 0.4, 0.8]}]})
        samples = driven.get("probes", [])
        positions = [sample["values"]["Player:position:x"] for sample in samples]
        addons_require(driven.get("scripted_complete") and driven.get("exit_code") == 0 and not driven["errors"]
                       and [s["frame"] for s in samples] == [0, 24, 48]
                       and positions[0] < positions[1] == positions[2], "template input or state samples differ")
        missing = addons_call(client, "game_run_template", {"duration": 1, "probes": [{"path": "Absent:visible"}]})
        addons_require(missing["errors"] and not missing["scripted_complete"], "missing probe passed")
        started = time.monotonic()
        hung = addons_call(client, "game_run_template", {"duration": 60, "timeout": 3, "user_args": ["--rah-hang"]})
        addons_require(hung.get("ended_by") == "timeout" and 3 <= hung.get("seconds", 0) <= 25 and time.monotonic() - started < 60, "template timeout was not enforced")
        slower = addons_call(client, "game_run_template", {"duration": 5, "fps": 30, "preset": PARITY_PRESET, "user_args": ["--rah-autoplay"]})
        addons_require(slower.get("exit_code") == 10 and slower.get("fps") == 30, "template run at a lower render rate differs")
        addons_call(client, "game_run_template", {"movie": {}}, error="movie_unsupported_headless")

        # A game that writes more than 100 MB of log still returns a capped answer, and the editor does not balloon.
        peak_before = process_peak_memory(editor_pid)
        nonce = secrets.token_hex(8)
        started = time.monotonic()
        spam = addons_call(client, "game_run_template", {"duration": 5, "timeout": 300, "user_args": ["--rah-autoplay", "--rah-spam", "--rah-nonce=" + nonce]})
        elapsed = time.monotonic() - started
        problems.extend(parity_log_bound_problems(spam, elapsed))
        problems.extend(parity_fresh_problems(spam, nonce, runs, seen))
        addons_require(spam.get("exit_code") == 10, "spam run did not reach its outcome")
        addons_require(process_peak_memory(editor_pid) - peak_before < 96 * 1024 * 1024, "reading a huge log grew the editor beyond the bound")

        parity_contained_runs(client, tmp, state)
        again = addons_call(client, "project_export", {"preset": PARITY_PRESET})
        problems.extend(parity_export_problems(again, workspace))
        addons_require(protocol_snapshot(workspace) == before, "export or template run changed project files")
        addons_require(client.close() == 0, "parity sandbox shutdown failed")
        stderr, client = client.stderr, None
        problems.extend(parity_sandbox_diagnostics(tmp / "parity-run", stderr))
    except Exception as error:
        problems.append(str(error) if isinstance(error, (AddonsFailure, RuntimeError, ValueError, rah_templates.TemplateError)) else "parity export and run checks failed")
    finally:
        if client is not None:
            try:
                if client.close() != 0:
                    problems.append("parity sandbox shutdown failed")
            except Exception:
                problems.append("parity sandbox cleanup failed")
    return problems

PARITY_EXTENSION = """[configuration]
entry_symbol = "probe_init"
compatibility_minimum = "4.4"

[libraries]
windows.debug.x86_64 = "res://ext_probe/probe.dll"
windows.release.x86_64 = "res://ext_probe/probe.dll"

[dependencies]
windows.debug.x86_64 = {{ "res://ext_probe/dep.bin": "{debug}" }}
windows.release.x86_64 = {{ "res://ext_probe/dep.bin": "{release}" }}
linux.x86_64 = {{ "res://ext_probe/dep.bin": "../../linux-only-escape" }}
"""


def parity_extension_run(cfg: rah_build.Config, tmp: Path, supplied: tuple[Path, str]) -> list[str]:
    """A GDExtension dependency target that would leave the export folder is refused before anything is written."""
    import rah_templates

    problems = []
    fixture = tmp / "parity-ext-fixture"
    shutil.copytree(REPO / "tests" / "fixtures" / "playtest", fixture)
    # Hidden from the editor's file system (so the sandbox does not try to load it), but still in the project folder.
    folder = fixture / "ext_probe"
    folder.mkdir()
    (folder / ".gdignore").write_bytes(b"")
    (folder / "dep.bin").write_bytes(b"dependency")
    config = folder / "probe.gdextension"
    config.write_text(PARITY_EXTENSION.format(debug="../../escape", release="../../escape"), encoding="utf-8", newline="\n")
    client = None
    try:
        client = start_client(cfg, fixture, tmp / "parity-ext", "parity-ext")
        initialize(client)
        workspace, state, runs = parity_install_templates(client, supplied)
        config = workspace / "ext_probe" / "probe.gdextension"
        addons_require(config.is_file(), "extension fixture missing from the workspace")
        session = workspace.parent
        listings = {path: set(os.listdir(path)) for path in (session, state)}
        runs_before = set(os.listdir(runs)) if runs.is_dir() else set()

        def refused(tool: str, target: str, reason: str, args: dict | None = None) -> None:
            result = addons_call(client, tool, args or {"preset": PARITY_PRESET}, error="unsafe_dependency_target", mentions=target)
            text = json.dumps(result)
            addons_require("res://ext_probe/probe.gdextension" in text and reason in text, "refusal does not name the extension and reason")

        cases = (("../../escape", "escapes"), ("/absolute/target", "absolute"), ("libs/../../x", "escapes"), ("a:b", "absolute"), (".. /x", "invalid"))
        for target, reason in cases:
            config.write_text(PARITY_EXTENSION.format(debug=target, release=target), encoding="utf-8", newline="\n")
            before = protocol_snapshot(workspace)
            refused("project_export", target, reason)
            refused("project_export", target, reason, {"preset": PARITY_PRESET, "debug": True})
            refused("game_run_template", target, reason, {"preset": PARITY_PRESET})
            addons_require(protocol_snapshot(workspace) == before, "a refused export changed project files")
        # Nothing was created: no run folder, nothing beside the session or the runs, nothing written outside.
        addons_require((set(os.listdir(runs)) if runs.is_dir() else set()) == runs_before, "a refused export created a run folder")
        addons_require({path: set(os.listdir(path)) for path in listings} == listings, "a refused export wrote beside the run folders")
        addons_require(not list(tmp.rglob("escape*")) and not list(tmp.rglob("linux-only-escape")), "a dependency was written outside the export folder")
        # The tags decide: a linux-only escape is irrelevant to a Windows export, and safe targets are accepted.
        config.write_text(PARITY_EXTENSION.format(debug="libs", release="libs/x64"), encoding="utf-8", newline="\n")
        before = protocol_snapshot(workspace)
        for debug in (False, True):
            safe = addons_call(client, "project_export", {"preset": PARITY_PRESET, "debug": debug})
            problems.extend(parity_export_problems(safe, workspace))
        addons_require(protocol_snapshot(workspace) == before, "an export changed project files")
        addons_require(client.close() == 0, "extension sandbox shutdown failed")
        stderr, client = client.stderr, None
        problems.extend(parity_sandbox_diagnostics(tmp / "parity-ext", stderr))
    except Exception as error:
        problems.append(str(error) if isinstance(error, (AddonsFailure, RuntimeError, ValueError, rah_templates.TemplateError)) else "parity extension checks failed")
    finally:
        if client is not None:
            try:
                if client.close() != 0:
                    problems.append("extension sandbox shutdown failed")
            except Exception:
                problems.append("extension sandbox cleanup failed")
    return problems


def parity_groups(cfg: rah_build.Config, tmp: Path, supplied: tuple[Path, str]) -> list[str]:
    """One official release, a remote scoring action, a no-input control and bounded cleanup."""
    from .playtest import playtest_job_pids, playtest_reply

    fixture = tmp / "group-fixture"
    shutil.copytree(REPO / "tests/fixtures/playtest", fixture)
    config = fixture / "project.godot"
    config.write_text(config.read_text(encoding="utf-8").replace("res://main.tscn", "res://instances.tscn"),
                      encoding="utf-8", newline="\n")
    before = protocol_snapshot(fixture)
    client = start_client(cfg, fixture, tmp / "group-data", "group")
    try:
        initialize(client)
        workspace, _, _ = parity_install_templates(client, supplied)
        original = protocol_snapshot(workspace)
        baseline = playtest_job_pids(client)
        names = ["guest", "idle", "host", "other"]
        network = {"host": "host", "checks": [{"path": ".:score", "expected": 1, "by": 1.2}]}
        probes = [{"path": ".:" + prop, "at": [0, 1.5]}
                  for prop in ("score", "scorer", "requested", "isolated", "peer_count", "server_on_entry")]
        probes.append({"path": "/root/GameState:frames", "at": [0, 1.5]})
        args = {"instances": names, "duration": 1.5, "network": network, "probes": probes,
                "plans": [{"instance": "guest", "timeline": [{"t": 0.2, "action": "move_right"}]}]}
        for action in (True, False):
            request = args if action else dict(args, plans=[{"instance": "guest", "timeline": []}])
            group = addons_call(client, "game_run_template", request)
            export = group["export"]
            addons_require(not parity_export_problems(export, workspace) and export["template"]["source"] == "official"
                           and not export["editor_errors"] and not export["editor_warnings"], "group export differs")
            rows = group["instances"]
            members = request["instances"]
            addons_require([p["instance"] for p in rows] == members and len({p["pid"] for p in rows}) == len(rows)
                           and len({p["run_id"] for p in rows}) == len(rows), "template player identities differ")
            net = group["network"]
            addons_require(net["status"] == "ready" and net["port"] > 0 and group["passed"] is action
                           and net["replication"] == {"passed": action, "failed_instances": [] if action else members},
                           "template membership or replication verdict differs")
            guest = rows[0]["peer_id"]
            for row in rows:
                host = row["instance"] == "host"
                addons_require(row["ended_by"] == "duration" and row["exit_code"] == 0 and row["scripted_complete"]
                               and not row["errors"] and not row["warnings"], "template player exit or diagnostics differ")
                addons_require([s for s in row["log"] if s.startswith("MEMBER_")] == [f"MEMBER_{row['pid']}"],
                               "template player logs crossed")
                first, last = row["probes"]
                addons_require(first["frame"] == 0 and first["values"][".:score"] == 0 and last["frame"] == 90
                               and first["values"]["/root/GameState:frames"] == 0
                               and first["values"][".:peer_count"] == len(rows) - 1
                               and first["values"][".:server_on_entry"] is host
                               and last["values"] == {".:score": int(action), ".:scorer": guest if action else 0,
                                                      ".:requested": action and row["instance"] == "guest",
                                                      ".:isolated": True, ".:peer_count": len(rows) - 1,
                                                      ".:server_on_entry": host, "/root/GameState:frames": 90},
                               "template player state differs")
            addons_require(playtest_job_pids(client) == baseline, "template group process leaked")

        pair = {"instances": ["guest", "host"], "duration": 30, "network": {"host": "host"}}
        # A score that arrives after the deadline must fail even if it matches at exit.
        late = addons_call(client, "game_run_template", dict(args, instances=pair["instances"], network={
            "host": "host", "checks": [{"path": ".:score", "expected": 1, "by": 0.1}]}))
        addons_require(not late["passed"] and late["network"]["status"] == "ready"
                       and late["network"]["replication"] == {"passed": False, "failed_instances": pair["instances"]}
                       and all(p["scripted_complete"] and p["exit_code"] == 0 and p["replication"][0]["status"] == "late"
                               and p["replication"][0]["actual"] == 1
                               and p["replication"][0]["settled_frame"] > p["replication"][0]["by_frame"]
                               for p in late["instances"]),
                       "template accepted a score after the deadline")
        startup = addons_call(client, "game_run_template", dict(pair, duration=1, network={"host": "host", "timeout": 0.001}))
        addons_require(not startup["passed"] and startup["network"]["status"] == "failed"
                       and [p["instance"] for p in startup["instances"]] == pair["instances"]
                       and all(not p["scripted_complete"] and p["exit_code"] != 0 for p in startup["instances"]),
                       "template accepted an incomplete startup")
        # The guest fails a probe after startup. The other player must observe a lost connection.
        lost = addons_call(client, "game_run_template", dict(pair, duration=2, plans=[
            {"instance": "guest", "probes": [{"path": ".:absent", "at": [0.2]}]}]))
        guest, host = lost["instances"]
        addons_require(not lost["passed"] and lost["network"]["status"] == "ready"
                       and not guest["scripted_complete"] and not host["scripted_complete"]
                       and guest["exit_code"] != 0 and host["exit_code"] != 0
                       and "Missing or non-scalar template probe" in str(guest["errors"])
                       and "Template loopback connection lost" in str(host["errors"]), "template lost peer went unnoticed")
        # The fixture hex-encodes its UTF-8 arguments into a line over the log limit.
        clipped = addons_call(client, "game_run_template", dict(pair, duration=0.5,
                              user_args=["--rah-args"] + ["\u754c" * 240] * 15))
        addons_require(not clipped["passed"] and clipped["network"]["status"] == "ready"
                       and [p["instance"] for p in clipped["instances"]] == pair["instances"]
                       and all(p.get("truncated") is True and not p["scripted_complete"] and p["ended_by"] == "duration"
                               and p["exit_code"] == 0 for p in clipped["instances"]), "truncated template group passed")
        addons_require(playtest_job_pids(client) == baseline, "failed template group leaked processes")
        expired = addons_call(client, "game_run_template", dict(pair, timeout=1, user_args=["--rah-hang"]))
        addons_require(not expired["passed"] and all(p["ended_by"] == "timeout" for p in expired["instances"])
                       and playtest_job_pids(client) == baseline, "template group timeout failed")
        pending = client.send("tools/call", {"name": "game_run_template", "arguments": pair})
        deadline = time.monotonic() + 20
        while len(playtest_job_pids(client) - baseline) < 2 and time.monotonic() < deadline:
            time.sleep(0.05)
        stop = client.send("tools/call", {"name": "game_stop", "arguments": {}})
        replies = {}
        for _ in range(2):
            reply = client.wait_for(lambda msg: msg.get("id") in (stop, pending), 20)
            addons_require(reply is not None, "template group stop timed out")
            replies[reply["id"]] = playtest_reply(reply)
        addons_require(replies[stop]["stopped"] and not replies[pending]["passed"]
                       and all(p["ended_by"] == "stopped" for p in replies[pending]["instances"])
                       and playtest_job_pids(client) == baseline, "template group stop failed")
        offline = addons_call(client, "game_run_template", {"instances": ["a", "b"], "duration": 0.25,
                              "plans": [{"instance": "b", "probes": [{"path": ".:isolated"}]}]})
        addons_require(offline["passed"] and "network" not in offline and not offline["instances"][0]["probes"]
                       and offline["instances"][1]["probes"][0]["values"][".:isolated"]
                       and playtest_job_pids(client) == baseline, "offline template group or recovery failed")
        addons_require(protocol_snapshot(workspace) == original and protocol_snapshot(fixture) == before,
                       "template group changed project files")
    finally:
        addons_require(client.close() == 0, "template group shutdown failed")
    return parity_sandbox_diagnostics(tmp / "group-data", client.stderr)


# The supervisor's warnings, by the first words of each.
PARITY_CHANNEL_NOTICES = {"deferred": "Upgrade deferred.", "rollback": "Upgrade failed startup checks.",
                          "integrity": "Update integrity check failed.", "unreadable": "Cannot read the update channel.",
                          "fallback": "Release failed startup checks."}


def parity_channel_request(client, method: str, params: dict, expect: tuple[str, ...] = ()) -> dict:
    """A reply, after checking the warnings and catalog refreshes that came before it.
    Build IDs cannot tell an upgrade from a rollback here: every release holds the same binaries."""
    rid = client.send(method, params)
    events = []

    def receive(message):
        if message.get("method") == "notifications/tools/list_changed":
            events.append("refresh")
        elif message.get("method") == "notifications/message":
            data = message.get("params", {}).get("data")
            events.append(next((key for key, text in PARITY_CHANNEL_NOTICES.items()
                                if isinstance(data, str) and data.startswith(text)), "other"))
        return message.get("id") == rid

    # A rollback stops one editor and starts two before it answers.
    reply = client.wait_for(receive, 600)
    name = params.get("name", method)
    addons_require(isinstance(reply, dict), f"channel gave no response to {name}")
    addons_require(events == list(expect), f"channel notices before {name} were {events}, expected {list(expect)}")
    return reply


def parity_channel_addons(root: Path, tmp: Path) -> list[str]:
    """Upgrade a disposable channel only after the client releases its verified add-on."""
    import sys
    import rah_package
    from .adapters import ADAPTER_ID, ADAPTER_SCENE, ADAPTER_UNDO_ACTION, JOB_SECONDS, adapters_replay_diagnostics
    from .addons import addons_reply
    from .common import MCPClient, fresh_fixture, isolated_env

    channel, data = tmp / "addon-channel", tmp / "addon-data"
    project = fresh_fixture(tmp, "addon-project", "adapters")
    saved = project / "rah/adapters" / ADAPTER_ID
    shutil.copytree(REPO / "tests/fixtures/api_1" / ADAPTER_ID, saved)
    (saved / ".gdignore").touch()
    original = protocol_snapshot(project)
    group = {"addons": [ADAPTER_ID]}
    stamp = ADAPTER_ID + "_stamp_note"
    rename = ADAPTER_ID + "_rename_status"

    def host(expect=()):
        return addons_reply(parity_channel_request(client, "tools/call", {"name": "host_info", "arguments": {}}, expect))

    def catalog(expect=()):
        result = parity_channel_request(client, "tools/list", {}, expect)["result"]
        names = {row["name"] for row in result["tools"]}
        addons_require(len(names) == len(result["tools"]) and not result.get("nextCursor"), "invalid add-on listing")
        return names

    def verified(job, op):
        args = {"job": job}
        deadline = time.monotonic() + JOB_SECONDS
        while addons_call(client, "job_status", args)["state"] == "running":
            addons_require(time.monotonic() < deadline, "channel adapter verification timed out")
            time.sleep(0.2)
        result = addons_call(client, "job_result", args)
        addons_require([(row["op"], row["state"]) for row in result["ops"]] == [(op, "verified")],
                       "channel adapter verification failed")

    def disabled(info):
        # Only the button is registered before the first enable in each editor.
        groups = [(g["id"], g["enabled"], g["tools"]) for g in info["addons"]]
        addons_require(info["tool_count"] == len(core) + 1 and groups == [(ADAPTER_ID, False, [rename])],
                       "hidden channel tools differ")

    def warning():
        event = client.wait_for(lambda m: m.get("method") == "notifications/message", 10)
        return event.get("params", {}).get("data") if event else None

    def enable(*, cached, button_state="verified"):
        addons_call(client, "scene_open", {"path": ADAPTER_SCENE})
        addons_call(client, "scene_save", {"path": ADAPTER_SCENE})
        jobs = addons_call(client, "addons_enable", group, changed=True)["adapter_jobs"]
        expected = [] if cached else ["rename_status", "stamp_note"]
        addons_require(sorted(job["op"] for job in jobs) == expected, "verification jobs differ")
        # Uncollected results would defer the update even without an enabled add-on.
        for job in jobs:
            verified(job["job"], job["op"])
        info = host()
        states = sorted((op["op"], op["state"]) for g in info["addons"] for op in g["adapters"]["ops"])
        addons_require(states == [("rename_status", button_state), ("stamp_note", "verified")], "adapter verdicts differ")
        addons_require(info["upgrade_ready"] and info["tool_count"] == len(core) + 2
                       and catalog() == core | {stamp, rename}, "enabled channel tools differ")

    def button():
        renamed = addons_call(client, rename, {"title": "after-upgrade"})
        addons_require(renamed["history"][ADAPTER_SCENE]["added"] == [ADAPTER_UNDO_ACTION],
                       "cached button did not record its undo step after upgrade")
        addons_call(client, "editor_undo", {"scene": ADAPTER_SCENE})

    problems = []
    stderr = []

    @contextlib.contextmanager
    def session(shutdowns):
        c = MCPClient([sys.executable, "-I", "-B", str(channel / "rah_channel.py"), "--project", str(project),
                       "--session", "addon", "--mode", "data", "--data-root", str(data)], isolated_env(tmp / "addon-env"))
        try:
            addons_require("result" in initialize(c), "channel with disabled add-on failed startup")
            yield c
        finally:
            code = c.close()
        addons_require(code == 0, "add-on channel shutdown failed")
        stderr.extend(c.stderr)
        problems.extend(parity_shutdown_problems(c.stderr, shutdowns))

    first = rah_package.publish_channel(root, rah_package.installed_files(root), channel)
    with session(2) as client:
        initial = host()
        core = catalog()
        rah_package.check_tool_inventory((root / "skill/SKILL.md").read_text(encoding="utf-8"), core)
        disabled(initial)
        workspace = Path(initial["project"]["path"])
        enable(cached=False)
        logs = workspace.parent / "logs"
        earlier = {p.name: p.read_bytes() for p in logs.glob("replay-*.log")}
        addons_require(set(earlier) == {"replay-1.log", "replay-2.log"}, "initial replay logs differ")
        with (root / "README.md").open("ab") as stream:
            stream.write(b"\n")
        second = rah_package.publish_channel(root, rah_package.installed_files(root), channel)
        addons_require(first != second, "add-on channel candidate unchanged")
        deferred = host(("deferred",))
        addons_require(deferred["upgrade_ready"] is True and deferred["pid"] == initial["pid"]
                       and [g["id"] for g in deferred["addons"] if g["enabled"]] == [ADAPTER_ID]
                       and catalog() == core | {stamp, rename},
                       "enabled add-on did not defer the update")
        output = workspace / "stamped.txt"
        called = addons_call(client, stamp, {"note": "deferred"})
        addons_require(output.read_bytes() == b"v1:deferred", "deferred tool did not write its output")
        addons_call(client, "addons_disable", group, changed=True)
        addons_call(client, stamp, {"note": "hidden"}, error="not_enabled")
        addons_require(catalog(("refresh",)) == core, "upgrade exposed disabled tools or lost core tools")
        updated = host()
        disabled(updated)
        addons_require(updated["pid"] != initial["pid"] and updated["project"] == initial["project"]
                       and output.read_bytes() == b"v1:deferred", "upgrade lost the add-on workspace")
        addons_call(client, "transaction_revert", {"id": called["transaction"]["id"]})
        addons_require(not output.exists(), "upgrade lost the add-on transaction")
        # Only documentation changed. The same editor and recordings retain their verdicts.
        enable(cached=True)
        cached = addons_call(client, stamp, {"note": "cached"})
        addons_require(output.read_bytes() == b"v1:cached", "cached method failed after upgrade")
        addons_call(client, "transaction_revert", {"id": cached["transaction"]["id"]})
        addons_require(not output.exists(), "cached method revert left the replay input changed")
        check = addons_call(client, "addons_adapter_verify", {"addon": ADAPTER_ID, "op": "stamp_note"})
        verified(check["job"], "stamp_note")
        button()

    # Reproduce a stopped editor's last on-disk state without hanging a plugin or killing a process.
    state = workspace.parent / "state/adapters"
    marker = state / "inflight.json"
    for case in ("recovery", "upgrade", "fallback"):
        ops = json.loads((state / "verification.json").read_bytes())["ops"]
        addons_require(ops[ADAPTER_ID + "/rename_status"]["state"] == "verified", "button was not verified before restart")
        with marker.open("x", encoding="utf-8") as stream:
            json.dump(dict(tool=rename, addon=ADAPTER_ID, op="rename_status", started=1), stream)
        if case == "upgrade":
            # Close the first connection before acting on its one-time warning.
            with session(1) as client:
                addons_require(not marker.exists(), "first editor did not consume the marker")
        if case == "fallback":
            # The rejected editor consumes the marker before its identity check.
            build = root / "build.json"
            original_build = build.read_bytes()
            try:
                build.write_text(json.dumps(dict(json.loads(original_build), module="0" * 64)), encoding="utf-8")
                rah_package.publish_channel(root, rah_package.installed_files(root), channel)
            finally:
                build.write_bytes(original_build)
        with session(1 if case == "recovery" else 2) as client:
            if case == "fallback":
                reason = warning()
                addons_require(isinstance(reason, str) and reason.startswith(PARITY_CHANNEL_NOTICES["fallback"]),
                               "missing release fallback warning")
            payload = warning()
            notices = payload.get("notices", []) if isinstance(payload, dict) else []
            addons_require([(n["kind"], n["addon"], n["op"], n["tool"]) for n in notices] ==
                           [("adapter_hung", ADAPTER_ID, "rename_status", rename)]
                           and "addons_adapter_verify" in notices[0]["message"]
                           and (case == "recovery" or "transaction_list" in notices[0]["message"]),
                           f"interrupted button notice differs after {case}")
            recovered = host()
            disabled(recovered)
            addons_require(not marker.exists() and recovered["project"] == initial["project"], "wrong recovery workspace")
            if case == "upgrade":
                with (root / "README.md").open("ab") as stream:
                    stream.write(b"\n")
                rah_package.publish_channel(root, rah_package.installed_files(root), channel)
                addons_require(catalog(("refresh",)) == core and host()["pid"] != recovered["pid"], "upgrade did not run")
            enable(cached=True, button_state="hung")
            refused = addons_call(client, rename, {"title": "blocked"}, error="adapter_mismatch")
            details = protocol_error_details(refused)
            addons_require(details.get("state") == "hung" and details.get("recommendation") == "addons_adapter_verify",
                           "missing button recovery recommendation")
            check = addons_call(client, "addons_adapter_verify", {"addon": ADAPTER_ID, "op": "rename_status"})
            verified(check["job"], "rename_status")
            button()
    addons_require(all((logs / name).read_bytes() == content for name, content in earlier.items()),
                   "channel upgrade changed earlier replay logs")
    addons_require(protocol_snapshot(project) == original, "channel changed the source project")
    return (problems + parity_sandbox_diagnostics(data, stderr, 8)
            + adapters_replay_diagnostics(data, (2, 1, 1, 0, 0, 1, 0, 1)))


def parity_channel(root: Path, tmp: Path) -> list[str]:
    """Use only staged files. A documentation change gives this build two valid release IDs."""
    import sys
    import rah_package
    from .addons import addons_reply
    from .common import MCPClient, fresh_fixture, isolated_env

    channel = tmp / "channel"
    data = tmp / "channel-data"
    catalog = tmp / "channel-projects.json"
    original = json.dumps({"other": fresh_fixture(tmp, "channel-one").name}).encode()
    moved = json.dumps({"other": fresh_fixture(tmp, "channel-two").name}).encode()
    catalog.write_bytes(original)
    problems = []

    def check_logs(label, stderr, launches=None):
        problems.extend(f"channel {label} {problem}" for problem in parity_sandbox_diagnostics(data, stderr, launches))

    def publish():
        return rah_package.publish_channel(root, rah_package.installed_files(root), channel)

    def pointer():
        return json.loads((channel / "channel.json").read_bytes())

    def call(client, name, args=None, expect=()):
        return addons_reply(parity_channel_request(client, "tools/call", {"name": name, "arguments": args or {}}, expect))

    @contextlib.contextmanager
    def session(label, launches, shutdowns):
        """One supervisor. `launches` counts every editor started on the data root by the time it exits."""
        client = MCPClient([sys.executable, "-I", "-B", str(channel / "rah_channel.py"),
                            "--project", str(channel / "example"), "--session", "upgrade",
                            "--projects", str(catalog),
                            "--data-root", str(data)], isolated_env(tmp / "channel-user"))
        try:
            addons_require("result" in initialize(client), label + " session did not start")
            yield client
        except BaseException:
            # Keep the first failure. The process job still ends every child.
            with contextlib.suppress(Exception):
                client.close()
            raise
        code = client.close()
        check_logs(label, client.stderr, launches)
        problems.extend(f"channel {label} {problem}" for problem in parity_shutdown_problems(client.stderr, shutdowns))
        addons_require(code == 0, label + " session shutdown failed")

    first = publish()
    scene = "res://main.tscn"
    field = dict(scene=scene, node="Label", property="text")
    # Four editors: the first release, the upgrade, the refused candidate and the restored release.
    with session("upgrade", 4, 4) as client:
        initial = call(client, "host_info")
        addons_require(initial["upgrade_ready"] is True, "fresh channel session is not ready to upgrade")
        call(client, "scene_open", {"path": scene})
        call(client, "node_set_property", dict(field, value="retained", save=False))
        with (root / "README.md").open("ab") as stream:
            stream.write(b"\n")
        second = publish()
        addons_require(second != first and pointer() == {"current": second, "previous": first},
                       "channel candidate unchanged")
        busy = call(client, "host_info", expect=("deferred",))
        addons_require(busy["upgrade_ready"] is False and busy["pid"] == initial["pid"], "unsaved edit restarted editor")
        # Warn again only when the reason for deferral changes.
        addons_require(call(client, "host_info")["pid"] == initial["pid"], "deferred upgrade restarted editor")
        call(client, "scene_save", {"path": scene})
        # The alias names still match, but a new launcher would open another folder.
        catalog.write_bytes(moved)
        held = call(client, "host_info", expect=("deferred",))
        addons_require(held["upgrade_ready"] and "other" in held["projects"] and held["pid"] == initial["pid"],
                       "catalog change restarted the ready editor")
        addons_require(call(client, "host_info")["pid"] == initial["pid"], "catalog deferral did not persist")
        catalog.write_bytes(original)
        # Identify diagnostics that predate each switch. Check all logs again after shutdown.
        check_logs("before upgrade", [])
        # A warning here would mean the candidate was refused and the old release restarted.
        listing = parity_channel_request(client, "tools/list", {}, ("refresh",))["result"]["tools"]
        updated = call(client, "host_info")
        call(client, "scene_open", {"path": scene})
        addons_require(updated["pid"] != initial["pid"] and updated["build_id"] == initial["build_id"]
                       and len(listing) == updated["tool_count"] == initial["tool_count"]
                       and call(client, "node_get_property", field)["value"] == "retained",
                       "idle upgrade lost tools or saved edit")
        check_logs("before rollback", [])
        # A self-consistent inventory with the wrong module ID must fail the live handshake.
        marker = root / "build.json"
        marker.write_text(json.dumps(dict(json.loads(marker.read_bytes()), module="0" * 64)), encoding="utf-8")
        third = publish()
        addons_require(pointer() == {"current": third, "previous": second}, "channel pointer differs")
        listing = parity_channel_request(client, "tools/list", {}, ("rollback", "refresh"))["result"]["tools"]
        restored = call(client, "host_info")
        call(client, "scene_open", {"path": scene})
        addons_require(restored["pid"] != updated["pid"] and restored["build_id"] == initial["build_id"]
                       and len(listing) == restored["tool_count"] == initial["tool_count"]
                       and call(client, "node_get_property", field)["value"] == "retained",
                       "failed upgrade did not restore the previous backend")
        # The refused release is not tried again on the next discovery call.
        addons_require(call(client, "host_info")["pid"] == restored["pid"], "refused release was retried")
    # A new session finds the refused release current and starts the previous one.
    addons_require(pointer() == {"current": third, "previous": second}, "channel pointer changed without a publish")
    # Two more editors: the refused candidate again, then the previous release.
    with session("fallback", 6, 2) as client:
        cold = call(client, "host_info", expect=("fallback",))
        call(client, "scene_open", {"path": scene})
        addons_require(cold["build_id"] == initial["build_id"] and cold["session"] == initial["session"]
                       and cold["project"]["path"] == initial["project"]["path"]
                       and call(client, "node_get_property", field)["value"] == "retained",
                       "cold fallback lost the saved edit")
        addons_require(call(client, "host_info")["pid"] == cold["pid"], "refused release was retried after a cold start")
    return problems


PARITY_COLLISION_KINDS = ("trimesh", "convex", "multiple_convex")


def parity_vector(x: float, y: float, z: float) -> dict:
    return {"type": "Vector3", "text": f"Vector3({x}, {y}, {z})"}


def parity_ball(name: str, x: float = 0) -> list[dict]:
    """A unit sphere body three metres up, over the slab at the same x."""
    return [{"name": name, "type": "RigidBody3D", "properties": {"position": parity_vector(x, 3, 0)}},
            {"name": name + "Shape", "type": "CollisionShape3D", "parent": name,
             "properties": {"shape": {"resource": "res://ball.tres"}}}]


def parity_mesh_collision(client, scene: str, node: str, name: str, kind: str) -> dict:
    """Generate collision for the mesh called name and check the result contract."""
    made = addons_call(client, "mesh_create_collision", {"scene": scene, "node": node, "kind": kind})
    body = ("" if node == "." else node + "/") + name + "_col"
    shapes = made.get("shapes")
    addons_require(made.get("scene") == scene and made.get("node") == node and made.get("kind") == kind
                   and made.get("body") == body, "generated collision identity differs")
    addons_require(isinstance(shapes, list) and shapes and made.get("shape_count") == len(shapes) == len(set(shapes))
                   and all(isinstance(shape, str) and shape.startswith(body + "/") for shape in shapes)
                   and (kind == "multiple_convex" or len(shapes) == 1), "generated collision shapes differ")
    return made


def parity_unclean(label: str, run: dict) -> list[str]:
    clean = run.get("errors") == [] and run.get("ended_by") == "duration" and run.get("exit_code") == 0
    return [] if clean else [f"{label} run did not finish cleanly"]


def parity_runs(client, scene: str, duration: float, probes: list[dict]) -> dict:
    """Run a saved scene in the sandbox, then as the main scene of the official exported player."""
    path = f"res://{scene}.tscn"
    data = addons_call(client, "game_run", {"scene": path, "duration": duration, "probes": probes})
    addons_call(client, "settings_set", {"key": "application/run/main_scene", "value": path})
    template = addons_call(client, "game_run_template", {"preset": PARITY_PRESET, "duration": duration, "timeout": 120, "probes": probes})
    addons_require(template.get("export", {}).get("template") == {"source": "official"} and template.get("exit_code") == 0
                   and template.get("scripted_complete") is True, f"{scene} template run was not the official player's complete run")
    return {scene + " data": data, scene + " template": template}


def parity_view(client) -> dict:
    """Author res://view.tscn: a painted box, an environment, and a camera and light aimed with node_look_at_3d.

    Returns the saved values a run of the scene must read back, by probe path."""
    scene = "res://view.tscn"
    for name, kind, properties in (
            ("paint", "StandardMaterial3D", {"albedo_color": {"type": "Color", "text": "Color(0.25, 0.5, 0.75, 1)"}}),
            ("crate", "BoxMesh", {"size": parity_vector(2, 1, 3), "material": {"resource": "res://paint.tres"}}),
            ("sky", "Environment", {"ambient_light_energy": 0.5})):
        addons_call(client, "resource_create", {"path": f"res://{name}.tres", "class": kind, "properties": properties})
    addons_call(client, "scene_build", {"path": scene, "nodes": [
        {"name": "View", "type": "Node3D"},
        {"name": "Crate", "type": "MeshInstance3D", "properties": {"mesh": {"resource": "res://crate.tres"}}},
        {"name": "Sky", "type": "WorldEnvironment", "properties": {"environment": {"resource": "res://sky.tres"}}},
        {"name": "Sun", "type": "DirectionalLight3D", "properties": {"position": parity_vector(0, 5, 0), "light_energy": 2.5}},
        # The rig is offset, so only a world-space aim from (2, 3, 6) gives the expected angles.
        {"name": "Rig", "type": "Node3D", "properties": {"position": parity_vector(-2, 0, 2), "scale": parity_vector(2, 2, 2)}},
        {"name": "Camera", "type": "Camera3D", "parent": "Rig", "properties": {"position": parity_vector(2, 1.5, 2), "fov": 50}}]})
    # From (2, 3, 6) the target lies along (-3, -2, -6), length 7. The sun points straight down, which needs its own up.
    addons_call(client, "node_look_at_3d", {"scene": scene, "node": "Rig/Camera", "target": [-1, 1, 0], "save": True})
    addons_call(client, "node_look_at_3d", {"scene": scene, "node": "Sun", "target": [0, 0, 0], "up": [0, 0, -1], "save": True})
    return {"Rig/Camera:rotation:x": -math.asin(2 / 7), "Rig/Camera:rotation:y": math.atan2(3, 6), "Rig/Camera:rotation:z": 0,
            "Rig/Camera:fov": 50, "Sun:basis:z:y": 1, "Sun:basis:y:z": -1, "Sun:light_energy": 2.5,
            "Sky:environment:ambient_light_energy": 0.5, "Crate:mesh:size:z": 3, "Crate:mesh:material:albedo_color:b": 0.75}


def parity_view_problems(label: str, run: dict, expected: dict) -> list[str]:
    """Every sample of the static scene must hold the authored values."""
    problems = parity_unclean(label, run)
    samples = [sample.get("values", {}) for sample in run.get("probes", [])]
    for path, want in expected.items():
        values = [sample.get(path) for sample in samples]
        if not values or not all(type(value) in (int, float) and math.isclose(value, want, abs_tol=1e-4) for value in values):
            problems.append(f"{label} run: {path} differs from the authored scene")
    return problems


def parity_fall_problems(label: str, run: dict, paths: list[str], landed: bool) -> list[str]:
    """Each ball starts three metres up, then rests on the one metre thick slab or falls past it."""
    problems = parity_unclean(label, run)
    samples = run.get("probes", [])
    for path in paths:
        heights = [sample.get("values", {}).get(path) for sample in samples]
        if ([sample.get("frame") for sample in samples[:3]] != [0, 90, 114]
                or not all(type(y) in (int, float) for y in heights) or not 2.9 < heights[0] < 3.1):
            problems.append(f"{label} run lacks falling-body samples")
        elif landed and not all(0.8 < y < 1.2 for y in heights[1:]):
            problems.append(f"{label} run: the body did not rest on the generated collision")
        elif not landed and not heights[2] < heights[1] < -3:
            problems.append(f"{label} run: the body was stopped without generated collision")
    return problems


def parity_ray_problems(client, scene: str, landed: bool, runs: dict) -> list[str]:
    """A sandbox-only physics query beside the ball hits the generated floor body, or nothing without it,
    and its ball state agrees with the ordinary sandbox and official player probes at the same moment."""
    label = scene + " physics"
    frames = [0, 90, 114]
    run = addons_call(client, "game_run", {"scene": f"res://{scene}.tscn", "duration": 2, "physics_3d": {
        "at": [frame / 60 for frame in frames], "nodes": ["Ball"], "rays": [{"from": [1.5, 5, 0], "to": [1.5, -5, 0]}]}})
    problems = parity_unclean(label, run)
    queries = run.get("physics_3d")
    if (not isinstance(queries, list) or [q.get("frame") for q in queries] != frames
            or any(q.get("status") != "ok" for q in queries)):
        return problems + [f"{label} run lacks its physics samples"]
    query = queries[1]
    objects, rays = query.get("objects"), query.get("rays")
    if not isinstance(objects, list) or len(objects) != 1 or not isinstance(rays, list) or len(rays) != 1:
        return problems + [f"{label} query result shape differs"]
    ball, ray = objects[0], rays[0]
    if (ball.get("node") != "Ball" or ball.get("status") != "ok" or ball.get("type") != "RigidBody3D"
            or type(ball.get("collision_layer")) is not int or type(ball.get("collision_mask")) is not int):
        problems.append(f"{label} query: ball object differs")
    if landed:
        position, normal = ray.get("position"), ray.get("normal")
        if (ray.get("status") != "hit" or ray.get("collider") != "Floor_col"
                or not isinstance(position, list) or len(position) != 3 or not isinstance(normal, list) or len(normal) != 3
                or not all(type(v) in (int, float) for v in position + normal)
                or not (math.isclose(position[0], 1.5, abs_tol=1e-3) and math.isclose(position[1], 0.5, abs_tol=1e-3)
                        and math.isclose(position[2], 0, abs_tol=1e-3))
                or not all(math.isclose(a, b, abs_tol=1e-3) for a, b in zip(normal, (0, 1, 0)))
                or "shape" not in ray or type(ray.get("collision_layer")) is not int
                or type(ray.get("collision_mask")) is not int):
            problems.append(f"{label} query: the ray did not hit the generated floor body")
    elif ray != {"status": "miss"}:
        problems.append(f"{label} query: the ray hit something without generated collision")
    heights = {q["frame"]: q["objects"][0]["position"][1] for q in queries}
    for other, data in runs.items():
        values = {s["frame"]: s["values"]["Ball:position:y"] for s in data["probes"]}
        for frame in frames:
            if not math.isclose(heights[frame], values[frame], abs_tol=1e-5 if frame == 0 else 1e-3):
                problems.append(f"{label} query: the ball disagrees with the {other} run at frame {frame}")
    return problems


PARITY_ROUTE_SCRIPT = """extends Node3D

var polygons: int = -1
var detour: float = -1.0
var bend: float = -1.0
var miss: float = -1.0
var island_gap: float = -1.0


func _physics_process(_delta: float) -> void:
\tvar map: RID = get_world_3d().navigation_map
\tif detour >= 0.0 or NavigationServer3D.map_get_iteration_id(map) == 0:
\t\treturn
\tvar start: Vector3 = Vector3(-4.0, 0.5, -3.0)
\tvar goal: Vector3 = Vector3(4.0, 0.5, -3.0)
\tvar island: Vector3 = Vector3(12.0, 0.5, 0.0)
\tvar path: PackedVector3Array = NavigationServer3D.map_get_path(map, start, goal, true)
\tif path.size() < 2:
\t\treturn
\tvar length: float = 0.0
\tvar deepest: float = path[0].z
\tfor i: int in range(1, path.size()):
\t\tlength += path[i - 1].distance_to(path[i])
\t\tdeepest = maxf(deepest, path[i].z)
\tvar away: PackedVector3Array = NavigationServer3D.map_get_path(map, start, island, true)
\tvar region: NavigationRegion3D = get_node("../Region") as NavigationRegion3D
\tpolygons = region.navigation_mesh.get_polygon_count()
\tbend = deepest
\tmiss = path[path.size() - 1].distance_to(goal)
\tisland_gap = (start if away.is_empty() else away[away.size() - 1]).distance_to(island)
\tdetour = length
"""
PARITY_ROUTE = {"start": [-4, 0.5, -3], "end": [4, 0.5, -3]}
PARITY_ROUTE_PROBES = ("polygons", "detour", "bend", "miss", "island_gap")


def parity_route(client) -> dict:
    """Author res://route.tscn: a U-shaped walkway whose ends face each other across a gap, plus a detached island.

    Bakes the region with navigation_bake_3d and checks navigation_path_3d on it. Returns the bake and the detour."""
    scene = "res://route.tscn"
    listing = {tool["name"]: tool.get("inputSchema", {}) for tool in client.request("tools/list", timeout=900)["result"]["tools"]}
    bake, route = listing.get("navigation_bake_3d", {}), listing.get("navigation_path_3d", {})
    addons_require(set(bake.get("required", [])) == {"scene", "node"} and set(bake.get("properties", {})) == {"scene", "node", "save"}
                   and bake["properties"]["save"].get("default") is True, "navigation_bake_3d schema differs")
    addons_require(set(route.get("required", [])) == {"scene", "node", "start", "end"}
                   and set(route.get("properties", {})) == {"scene", "node", "start", "end", "tolerance"}
                   and route["properties"]["tolerance"].get("default") == 0.5, "navigation_path_3d schema differs")
    addons_call(client, "script_write", {"path": "res://route.gd", "source": PARITY_ROUTE_SCRIPT})
    # Walkable tops sit at y 0.5. The legs join only through the bridge at z 2..4; the island is five metres clear.
    slabs = {"Left": ((2, 1, 8), (-4, 0, 0)), "Right": ((2, 1, 8), (4, 0, 0)),
             "Bridge": ((10, 1, 2), (0, 0, 3)), "Island": ((4, 1, 4), (12, 0, 0))}
    # Offset the region and counter-translate the slabs so the probes test world coordinates.
    nodes = [{"name": "Route", "type": "Node3D"}, {"name": "Region", "type": "NavigationRegion3D",
             "properties": {"position": parity_vector(10, 0, 0)}}]
    for name, (size, position) in slabs.items():
        mesh = f"res://route_{name.lower()}.tres"
        addons_call(client, "resource_create", {"path": mesh, "class": "BoxMesh", "properties": {"size": parity_vector(*size)}})
        nodes.append({"name": name, "type": "MeshInstance3D", "parent": "Region",
                      "properties": {"mesh": {"resource": mesh}, "position": parity_vector(position[0] - 10, *position[1:])}})
    nodes.append({"name": "Probe", "type": "Node3D", "script": "res://route.gd"})
    addons_call(client, "scene_build", {"path": scene, "nodes": nodes})
    region = {"scene": scene, "node": "Region"}
    # No navigation mesh exists yet; save is left out, so the bake must save by default.
    baked = addons_call(client, "navigation_bake_3d", region)
    addons_require(baked.get("scene") == scene and baked.get("node") == "Region"
                   and all(type(baked.get(key)) is int and baked[key] > 0 for key in ("vertex_count", "polygon_count")),
                   "navigation bake result differs")
    found = addons_call(client, "navigation_path_3d", dict(region, **PARITY_ROUTE))
    path = found.get("path")
    addons_require(found.get("reachable") is True and isinstance(path, list) and len(path) >= 3
                   and all(isinstance(point, list) and len(point) == 3 and all(type(v) in (int, float) for v in point) for point in path),
                   "navigation path result differs")
    walked = sum(math.dist(a, b) for a, b in zip(path, path[1:]))
    # The straight line is 8 metres over the gap; the route through the bridge is about 18.
    addons_require(type(found.get("distance")) in (int, float) and math.isclose(found["distance"], walked, abs_tol=1e-3)
                   and 12 < walked < 24 and max(point[2] for point in path) > 2
                   and math.dist(path[0], PARITY_ROUTE["start"]) <= 0.5 and math.dist(path[-1], PARITY_ROUTE["end"]) <= 0.5,
                   "navigation path does not take the detour")
    away = addons_call(client, "navigation_path_3d", dict(region, start=PARITY_ROUTE["start"], end=[12, 0.5, 0]))
    addons_require(away.get("reachable") is False and isinstance(away.get("path"), list)
                   and type(away.get("distance")) in (int, float), "navigation path reaches the detached island")
    # Aim 0.8 above the baked surface to distinguish the default tolerance from one metre.
    high = dict(region, start=PARITY_ROUTE["start"], end=[4, path[-1][1] + 0.8, -3])
    addons_require(addons_call(client, "navigation_path_3d", high).get("reachable") is False
                   and addons_call(client, "navigation_path_3d", dict(high, tolerance=1)).get("reachable") is True,
                   "navigation path tolerance differs")
    return {"polygons": baked["polygon_count"], "detour": walked}


def parity_route_problems(label: str, run: dict, expected: dict) -> list[str]:
    """The running game loads the saved bake and finds the same detour and the same dead end."""
    problems = parity_unclean(label, run)
    samples = run.get("probes", [])
    values = samples[-1].get("values", {}) if samples else {}
    got = {name: values.get("Probe:" + name) for name in PARITY_ROUTE_PROBES}
    if not all(type(value) in (int, float) for value in got.values()):
        return problems + [f"{label} run lacks navigation samples"]
    if got["polygons"] != expected["polygons"]:
        problems.append(f"{label} run: the navigation mesh is not the saved bake")
    if not (math.isclose(got["detour"], expected["detour"], abs_tol=1) and got["bend"] > 2 and got["miss"] <= 0.5):
        problems.append(f"{label} run: the path does not take the baked detour")
    if not got["island_gap"] > 4:
        problems.append(f"{label} run: the path reaches the detached island")
    return problems


PARITY_MOTION_SCRIPT = """extends Node3D

var slide_peak: float = -1.0
var slide_mid_y: float = -1.0
var slide_end: float = -1.0
var slide_time: float = -1.0
var tilt_peak: float = -1.0
var tilt_end: float = -1.0
var tilt_time: float = -1.0
var played: String = ""
var touched: bool = false
var clock: float = 0.0
var started: float = 0.0
var skeleton: Skeleton3D
var player: AnimationPlayer
var tip: int = -1


func _ready() -> void:
\t# Include padded NodePath literals in both playback and the cold pack comparison.
\tskeleton = get_node(^"../Model/Skeleton3D") as Skeleton3D
\tplayer = get_node(^"../Player") as AnimationPlayer
\ttip = skeleton.find_bone("Tip")
\tif skeleton.find_bone("Root") < 0 or tip < 0:
\t\treturn
\tplayer.play("moves/Slide")


func _process(delta: float) -> void:
\tclock += delta
\ttouched = touched or Input.is_anything_pressed()
\tif tip < 0:
\t\treturn
\tvar at: Vector3 = skeleton.get_bone_pose_position(tip)
\tvar turn: float = skeleton.get_bone_pose_rotation(tip).get_euler().z
\tif player.current_animation == "moves/Slide":
\t\tif at.x > slide_peak:
\t\t\tslide_peak = at.x
\t\t\tslide_mid_y = at.y
\telif player.current_animation == "moves/Tilt":
\t\ttilt_peak = maxf(tilt_peak, turn)
\t# Redot 26.3 can emit animation_finished twice. Observe the stopped player directly.
\telif not player.is_playing() and slide_time < 0.0:
\t\tplayed += String(player.assigned_animation) + ";"
\t\tslide_end = absf(at.x)
\t\tslide_time = clock - started
\t\tstarted = clock
\t\tplayer.play("moves/Tilt")
\telif not player.is_playing() and tilt_time < 0.0:
\t\tplayed += String(player.assigned_animation) + ";"
\t\ttilt_end = absf(turn)
\t\ttilt_time = clock - started
"""
PARITY_MOTION_PROBES = ("slide_peak", "slide_mid_y", "slide_end", "slide_time", "tilt_peak", "tilt_end", "tilt_time", "played", "touched")


def parity_motion(client) -> None:
    """Author a model, sibling player and imported clip library in res://motion.tscn."""
    scene = "res://motion.tscn"
    upload_asset(client, "res://motion.glb", animated_glb())
    addons_call(client, "script_write", {"path": "res://motion.gd", "source": PARITY_MOTION_SCRIPT})
    addons_call(client, "scene_build", {"path": scene, "nodes": [
        {"name": "Motion", "type": "Node3D"}, {"name": "Model", "instance": "res://motion.glb"},
        {"name": "Player", "type": "AnimationPlayer"}, {"name": "Probe", "type": "Node3D", "script": "res://motion.gd"}]})
    made = addons_call(client, "animation_library_import", {"scene": scene, "player": "Player",
                                                            "source": "Model/AnimationPlayer", "library": "moves"})
    addons_require(made.get("scene") == scene and made.get("player") == "Player" and made.get("library") == "moves",
                   "animation library import identity differs")
    addons_require(set(made["animations"]) == {"moves/Slide", "moves/Tilt"}, "imported clips differ")


def parity_motion_problems(label: str, run: dict) -> list[str]:
    """Both clips play in order on the real Tip bone, within their length, with no input."""
    problems = parity_unclean(label, run)
    samples = run.get("probes", [])
    values = samples[-1].get("values", {}) if samples else {}
    got = {name: values.get("Probe:" + name) for name in PARITY_MOTION_PROBES}
    numbers = [got[name] for name in PARITY_MOTION_PROBES[:7]]
    if not all(type(value) in (int, float) for value in numbers):
        return problems + [f"{label} run lacks animation samples"]
    if got["played"] != "moves/Slide;moves/Tilt;":
        problems.append(f"{label} run: the imported clips did not both finish in order")
    if not (0.9 < got["slide_peak"] < 1.05 and math.isclose(got["slide_mid_y"], 1, abs_tol=1e-3) and 0 <= got["slide_end"] < 0.05):
        problems.append(f"{label} run: moves/Slide did not move the Tip bone out and back")
    if not (0.70 < got["tilt_peak"] < 0.82 and 0 <= got["tilt_end"] < 0.05):
        problems.append(f"{label} run: moves/Tilt did not turn the Tip bone and back")
    if not all(0.9 < got[name] < 1.3 for name in ("slide_time", "tilt_time")):
        problems.append(f"{label} run: clip playback time is out of bounds")
    if got["touched"] is not False:
        problems.append(f"{label} run received input")
    return problems


PARITY_MOTION_AT = (0.25, 0.75, 1.25, 1.75, 2.8)


def parity_motion_3d_problems(client, runs: dict) -> list[str]:
    """A sandbox-only motion_3d read of Player shows Slide, then Tilt, progressing at normal speed and
    then cleanly stopped, at clip positions that agree with the Tip bone probes of both players."""
    label = "motion animation"
    run = addons_call(client, "game_run", {"scene": "res://motion.tscn", "duration": 3,
                                           "motion_3d": {"at": list(PARITY_MOTION_AT), "nodes": ["Player"]}})
    problems = parity_unclean(label, run)
    reads = run.get("motion_3d")
    if (not isinstance(reads, list) or len(reads) != len(PARITY_MOTION_AT)
            or any(not isinstance(r, dict) or r.get("status") != "ok" for r in reads)):
        return problems + [f"{label} run lacks its motion samples"]
    frames, times, players = [r.get("frame") for r in reads], [r.get("t") for r in reads], []
    if (not all(type(f) is int for f in frames) or frames != sorted(set(frames))
            or not all(type(t) in (int, float) and math.isclose(t, at, abs_tol=0.05) for t, at in zip(times, PARITY_MOTION_AT))):
        return problems + [f"{label} run: motion sample times differ from the request"]
    for r in reads:
        objects = r.get("objects")
        if not isinstance(objects, list) or len(objects) != 1 or not isinstance(objects[0], dict):
            return problems + [f"{label} query result shape differs"]
        player = objects[0]
        numbers = [player.get(k) for k in ("length", "speed")]
        if player.get("playing"):
            numbers.append(player.get("position"))
        if (player.get("node") != "Player" or player.get("type") != "AnimationPlayer" or player.get("status") != "ok"
                or type(player.get("playing")) is not bool or not isinstance(player.get("animation"), str)
                or not all(type(v) in (int, float) and math.isfinite(v) for v in numbers)):
            return problems + [f"{label} query: player object differs"]
        players.append(player)
    expected = ("moves/Slide", "moves/Slide", "moves/Tilt", "moves/Tilt", "moves/Tilt")
    if [p["animation"] for p in players] != list(expected) or [p["playing"] for p in players] != [True] * 4 + [False]:
        problems.append(f"{label} query: Slide then Tilt did not play and stop in order")
    if not all(math.isclose(p["length"], 1, abs_tol=1e-3) for p in players):
        problems.append(f"{label} query: clip length differs from the imported clips")
    if not all(math.isclose(p["speed"], 1, abs_tol=1e-6) for p in players[:4]):
        problems.append(f"{label} query: playing speed differs from normal speed")
    moving = [p["position"] for p in players[:4]]
    if not (0 < moving[0] < moving[1] < 1 and 0 < moving[2] < moving[3] < 1):
        problems.append(f"{label} query: clip positions did not progress")
    if players[4].get("position", False) is not None or players[4]["speed"] != 0:
        problems.append(f"{label} query: the stopped clip still reports playback")
    # Slide starts with the scene; Tilt starts when the probe saw Slide stop.
    for other, data in runs.items():
        samples = data.get("probes", [])
        slide = samples[-1].get("values", {}).get("Probe:slide_time") if samples else None
        if type(slide) not in (int, float):
            continue
        want = (PARITY_MOTION_AT[0], PARITY_MOTION_AT[1], PARITY_MOTION_AT[2] - slide, PARITY_MOTION_AT[3] - slide)
        if not all(math.isclose(got, at, abs_tol=0.1) for got, at in zip(moving, want)):
            problems.append(f"{label} query: clip positions disagree with the {other} bone probes")
    return problems


def parity_audio_exit(client) -> None:
    """The external test script must release scene playback and leave real game leaks visible."""
    for scene in ("active", "paused", "orphan"):
        addons_call(client, "settings_set", {"key": "application/run/main_scene", "value": f"res://{scene}.tscn"})
        run = addons_call(client, "game_run_template", {
            "preset": PARITY_PRESET, "duration": 1, "timeout": 120,
            "probes": [{"path": p, "at": [0, 1]} for p in (".:frames", "Loop:playing", "Emitter:playing", "Loop:stream_paused")]})
        samples = run.get("probes", [])
        addons_require(run.get("export", {}).get("template") == {"source": "official"}
                       and run.get("scripted_complete") is True and run["ended_by"] == "duration"
                       and [row["frame"] for row in samples] == [0, 60]
                       and [row["values"][".:frames"] for row in samples] == [0, 60],
                       "template audio timeline differs")
        final = samples[-1]["values"]
        addons_require(final["Loop:stream_paused"] is (scene == "paused")
                       and (scene == "paused" or (final["Loop:playing"] and final["Emitter:playing"])),
                       "template did not reach the requested playback state")
        if scene == "orphan":
            audio_exit_orphan(run)
            addons_require(len(run["warnings"]) == len(run["errors"]) == 1, "template lost the orphan diagnostics")
        else:
            audio_exit_clean(run, "template " + scene)


def parity_collision(cfg: rah_build.Config, tmp: Path, supplied: tuple[Path, str]) -> list[str]:
    """Generated mesh collision stops a falling body in the sandbox run and in the official exported player."""
    import rah_templates

    problems = []
    fixture = tmp / "parity-collision-fixture"
    shutil.copytree(REPO / "tests" / "fixtures" / "playtest", fixture)
    # Keep the default compressed export for playback. A second preset exposes the raw tokens.
    presets = fixture / "export_presets.cfg"
    original = presets.read_text(encoding="utf-8")
    raw = original.replace("[preset.0", "[preset.1").replace('name="Windows Desktop"', 'name="Raw tokens"')
    raw = raw.replace("runnable=true", "runnable=false\nscript_export_mode=1")
    presets.write_text(original + "\n" + raw, encoding="utf-8")
    audio_exit_files(fixture)
    client = None
    try:
        client = start_client(cfg, fixture, tmp / "parity-collision", "parity-collision")
        initialize(client)
        listing = client.request("tools/list", timeout=900)["result"]["tools"]
        schema = {tool["name"]: tool for tool in listing}.get("mesh_create_collision", {}).get("inputSchema", {})
        props = schema.get("properties", {})
        addons_require(set(schema.get("required", [])) == {"scene", "node", "kind"} and set(props) == {"scene", "node", "kind", "save"}
                       and tuple(props["kind"].get("enum", ())) == PARITY_COLLISION_KINDS, "mesh_create_collision schema differs")
        template_schema = {tool["name"]: tool for tool in listing}.get("game_run_template", {}).get("inputSchema", {})
        addons_require("physics_3d" not in template_schema.get("properties", {}), "game_run_template schema offers physics_3d")
        addons_require("motion_3d" not in template_schema.get("properties", {}), "game_run_template schema offers motion_3d")
        parity_install_templates(client, supplied)
        problems.extend(check_template_timing(client))
        addons_call(client, "resource_create", {"path": "res://slab.tres", "class": "BoxMesh",
                                                "properties": {"size": parity_vector(4, 1, 4)}})
        addons_call(client, "resource_create", {"path": "res://ball.tres", "class": "SphereShape3D"})
        slab = {"mesh": {"resource": "res://slab.tres"}}
        # The mesh is the scene root in both; only floor.tscn gets generated collision.
        for scene in ("floor", "bare"):
            addons_call(client, "scene_build", {"path": f"res://{scene}.tscn", "nodes": [
                {"name": scene.capitalize(), "type": "MeshInstance3D", "properties": slab}] + parity_ball("Ball")})
        addons_call(client, "scene_build", {"path": "res://kinds.tscn", "nodes": [
            {"name": "World", "type": "Node3D"},
            {"name": "Hull", "type": "MeshInstance3D", "properties": dict(slab, position=parity_vector(-6, 0, 0))},
            {"name": "Parts", "type": "MeshInstance3D", "properties": dict(slab, position=parity_vector(6, 0, 0))}
        ] + parity_ball("HullBall", -6) + parity_ball("PartsBall", 6)})
        parity_mesh_collision(client, "res://floor.tscn", ".", "Floor", "trimesh")
        parity_mesh_collision(client, "res://kinds.tscn", "Hull", "Hull", "convex")
        parity_mesh_collision(client, "res://kinds.tscn", "Parts", "Parts", "multiple_convex")
        # The exported player runs the main scene, so each scene takes that place in turn.
        ball = ["Ball:position:y"]
        both = ["HullBall:position:y", "PartsBall:position:y"]
        for scene, paths, landed in (("floor", ball, True), ("bare", ball, False), ("kinds", both, True)):
            probe = [{"path": name, "at": [0, 1.5, 1.9]} for name in paths]
            runs = parity_runs(client, scene, 2, probe)
            for label, run in runs.items():
                problems.extend(parity_fall_problems(label, run, paths, landed))
            if scene != "kinds":
                problems.extend(parity_ray_problems(client, scene, landed, runs))
        # The aimed camera and light, and the resources behind the scene, read back the same in both players.
        expected = parity_view(client)
        for label, run in parity_runs(client, "view", 0.5, [{"path": path, "at": [0, 0.3]} for path in expected]).items():
            problems.extend(parity_view_problems(label, run, expected))
        # The baked route is saved scene data: both players path over it without baking.
        route = parity_route(client)
        for label, run in parity_runs(client, "route", 1, [{"path": "Probe:" + name, "at": [0.8]} for name in PARITY_ROUTE_PROBES]).items():
            problems.extend(parity_route_problems(label, run, route))
        # The imported clips play on the model's real skeleton in both players, untouched by input.
        parity_motion(client)
        runs = parity_runs(client, "motion", 3, [{"path": "Probe:" + name, "at": [2.8]} for name in PARITY_MOTION_PROBES])
        for label, run in runs.items():
            problems.extend(parity_motion_problems(label, run))
        # Check the complete serialized ../Model/Skeleton3D literal, including every padding byte.
        # Equal pack hashes alone cannot rule out stale bytes repeated across builds.
        export = addons_call(client, "project_export", {"preset": "Raw tokens"})
        addons_require(not any(export[k] for k in ("errors", "warnings", "editor_errors", "editor_warnings")),
                       "raw token export reported diagnostics")
        pack, = (Path(f["path"]) for f in export["files"] if f["name"].endswith(".pck"))
        literal = struct.pack("<4I I4s I8s I12s", 22, 0x80000003, 0, 0, 2, b"..", 5, b"Model", 10, b"Skeleton3D")
        addons_require(pack.read_bytes().count(literal) == 1, "missing or incorrectly padded motion NodePath")
        problems.extend(parity_motion_3d_problems(client, runs))
        parity_audio_exit(client)
        addons_require(client.close() == 0, "collision sandbox shutdown failed")
        stderr, client = client.stderr, None
        problems.extend(parity_sandbox_diagnostics(tmp / "parity-collision", stderr))
    except Exception as error:
        problems.append(str(error) if isinstance(error, (AddonsFailure, RuntimeError, ValueError, rah_templates.TemplateError)) else "parity collision checks failed")
    finally:
        if client is not None:
            try:
                if client.close() != 0:
                    problems.append("collision sandbox shutdown failed")
            except Exception:
                problems.append("collision sandbox cleanup failed")
    return problems


PARITY_ORDER_TEXTURE = "zz_order_0.png"

# Lexical export order differs from the editor's natural filename order.
PARITY_ORDER_SCRIPTS = ("zz_order_10.gd", "zz_order_2.gd", "zz_order_b.gd")


def parity_order_markers(client) -> None:
    """Create marker files whose live history leaves the export's collected paths out of name order."""
    # Exercise a live reimport as well as reverse creation of the script files.
    upload_asset(client, "res://" + PARITY_ORDER_TEXTURE, solid_png())
    addons_call(client, "import_set_options", {"path": "res://" + PARITY_ORDER_TEXTURE,
                                               "options": {"mipmaps/generate": True}})
    for name in reversed(PARITY_ORDER_SCRIPTS):
        addons_call(client, "script_write", {"path": "res://" + name,
                                             "source": "extends Node\n# " + name + "\n"})


def parity_order_problems(data: bytes, *, texture: str | None = None) -> list[str]:
    """Check binary settings and the storage order of marker payloads in an exported pack."""
    if len(data) < 40 or data[:4] != b"GDPC" or struct.unpack_from("<I", data, 4)[0] != 3:
        return ["exported pack is not a version 3 pack"]
    flags, base, at = struct.unpack_from("<IQQ", data, 20)
    if flags & 1:
        return ["exported pack directory is encrypted"]
    if texture:
        wanted = [(texture,)]
    else:
        wanted = [(".godot/imported/" + PARITY_ORDER_TEXTURE + "-",)]
        wanted += [(name + "c", name) for name in PARITY_ORDER_SCRIPTS]
    found: list[list[int]] = [[] for _ in wanted]
    settings_count = 0
    try:
        count, = struct.unpack_from("<I", data, at)
        at += 4
        for _ in range(count):
            size, = struct.unpack_from("<I", data, at)
            key = data[at + 4:at + 4 + size].rstrip(b"\0").decode().removeprefix("res://")
            at += 4 + size
            offset, length, md5 = struct.unpack_from("<QQ16s", data, at)
            at += 36
            if key == "project.godot":
                return ["exported pack stores the text project.godot"]
            if key == "project.binary":
                payload = data[base + offset:base + offset + length]
                if len(payload) != length or hashlib.md5(payload).digest() != md5:
                    return ["exported pack project.binary differs from its directory entry"]
                if len(payload) <= 8 or not payload.startswith(b"ECFG"):
                    return ["exported pack lacks binary settings after the ECFG header"]
                settings_count += 1
            for index, names in enumerate(wanted):
                if key in names or (not texture and index == 0 and key.startswith(names[0])):
                    payload = data[base + offset:base + offset + length]
                    if len(payload) != length or hashlib.md5(payload).digest() != md5:
                        return ["exported pack marker payload differs from its directory entry"]
                    found[index].append(offset)
    except (struct.error, UnicodeDecodeError):
        return ["exported pack directory is unreadable"]
    if settings_count != 1:
        return ["exported pack lacks exactly one valid project.binary"]
    if any(len(offsets) != 1 for offsets in found):
        return ["exported pack lacks exactly one payload per order marker"]
    order = [offsets[0] for offsets in found]
    # Only these payloads are compared: each is written while the export walks its collected paths.
    return [] if order == sorted(order) else ["exported pack stores marker payloads out of path order"]


@contextlib.contextmanager
def parity_delivery_session(cfg: rah_build.Config, portable: Path, fixture: Path, data: Path, root: Path, problems: list[str],
                            launches: int):
    """One portable launcher on the shared delivery workspace. After it closes, checks the logs of all
    `launches` editors started there so far."""
    from types import SimpleNamespace

    client = start_client(SimpleNamespace(work=portable, headless=getattr(cfg, "headless", False)), fixture, data,
                          "delivery", mode="data", template_config=cfg.path, delivery_root=root)
    try:
        initialize(client)
        info = addons_call(client, "host_info")
        addons_require(info.get("mode") == "data", "checked delivery session did not start in data mode")
        yield client, info
    finally:
        addons_require(client.close() == 0, "checked delivery shutdown failed")
        problems.extend(parity_sandbox_diagnostics(data, client.stderr, launches))
        problems.extend(parity_shutdown_problems(client.stderr, 1))


def parity_delivery(cfg: rah_build.Config, tmp: Path) -> list[str]:
    """Verify both published ZIPs with the portable launcher and a real cold rebuild."""
    import rah_package
    import rah_verify

    portable = tmp / "portable"
    for name, source in rah_package.payload(cfg.work).items():
        target = portable / "rah" / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
    fixture = tmp / "delivery-fixture"
    shutil.copytree(REPO / "tests/fixtures/playtest", fixture)
    before = protocol_snapshot(fixture)
    root = tmp / "checked"
    root.mkdir()
    problems: list[str] = []

    def session(launches: int):
        # Both sessions need one data root: the restart must find the first session's workspace.
        return parity_delivery_session(cfg, portable, fixture, tmp / "pack-data", root, problems, launches)

    def settings_export(client, label: str) -> tuple[dict, str]:
        run = addons_call(client, "project_export", {"preset": PARITY_PRESET})
        addons_require(run.get("template") == {"source": "official"} and not run["editor_errors"]
                       and not run["editor_warnings"] and not run.get("editor_diagnostics_truncated"),
                       f"{label} export has unexpected template or editor diagnostics")
        export_problems = parity_export_problems(run, workspace)
        addons_require(not export_problems, label + " " + "; ".join(export_problems))
        built, = [f for f in run["files"] if f["name"].endswith(".pck")]
        ordering = parity_order_problems(Path(built["path"]).read_bytes())
        addons_require(not ordering, label + " " + "; ".join(ordering))
        return run, built["sha256"]

    with session(1) as (client, initial):
        workspace = Path(initial["project"]["path"])
        # A deleted diagnostic scene must disappear from the pack's UID cache.
        diagnostic = "res://diagnostic.tscn"
        addons_call(client, "scene_create", {"path": diagnostic, "name": "Diagnostic"})
        if any(t["path"] == diagnostic for t in addons_call(client, "scene_list_open")["scenes"]):
            addons_call(client, "scene_close", {"path": diagnostic})
        addons_call(client, "file_delete", {"paths": [diagnostic]})
        # Live registration order differs from a cold import's filename order.
        for name in ("z_tint", "a_tint"):
            addons_call(client, "shader_write", {"path": "res://" + name + ".gdshader",
                                                 "source": "shader_type canvas_item;\n"})
        # A chunked model with an embedded texture must rebuild cold to the same pack.
        upload_asset(client, "res://large.glb", textured_glb(large=True))
        # Generated collision is saved scene data, so the cold rebuild must pack the same shape.
        addons_call(client, "resource_create", {"path": "res://slab.tres", "class": "BoxMesh"})
        addons_call(client, "scene_build", {"path": "res://solid.tscn", "nodes": [
            {"name": "World", "type": "Node3D"},
            {"name": "Slab", "type": "MeshInstance3D", "properties": {"mesh": {"resource": "res://slab.tres"}}}]})
        parity_mesh_collision(client, "res://solid.tscn", "Slab", "Slab", "trimesh")
        # Include the same camera rig and resources in both deliveries.
        parity_view(client)
        # The baked navigation mesh is saved scene data too.
        parity_route(client)
        # The animated model and its imported clip library must rebuild cold to the same pack.
        parity_motion(client)
        # Live creation history must not change where the pack stores each file.
        parity_order_markers(client)

        # Compare explicit settings writes in the same editor before testing a restart.
        key = "application/config/description"
        addons_call(client, "settings_set", {"key": key, "value": "parity first"})
        first = addons_call(client, "project_snapshot")
        _, first_pack = settings_export(client, "initial")
        addons_call(client, "settings_set_many", {"settings": {key: "parity second"}})
        _, second_pack = settings_export(client, "changed")
        addons_require(second_pack != first_pack, "changed setting left the pack unchanged")
        # Back-to-back writes can fall within a single filesystem timestamp tick.
        addons_call(client, "settings_set", {"key": key, "value": "temporary"})
        addons_call(client, "settings_set_many", {"settings": {key: "parity first"}})
        saved = addons_call(client, "project_snapshot")
        snapshot = saved["snapshot"]
        addons_require(snapshot == first["snapshot"] and saved["files"] == first["files"],
                       "restoring the live setting changed the saved project")
        addons_require(any(str(name).endswith("solid.tscn") for name in saved["files"]),
                       "snapshot lacks the generated collision scene")
        for asset in ("view.tscn", "sky.tres", "crate.tres", "paint.tres", "route.tscn", "route.gd", "route_island.tres",
                      "motion.tscn", "motion.gd", "motion.glb", PARITY_ORDER_TEXTURE, *PARITY_ORDER_SCRIPTS):
            addons_require(any(str(name).endswith(asset) for name in saved["files"]), "snapshot lacks " + asset)
        addons_require(any(str(name).endswith("large.glb") for name in saved["files"]),
                       "snapshot lacks the imported model")
        export, pack = settings_export(client, "restored")
        addons_require(pack == first_pack, "equal settings snapshots produced different packs")
        notices = {"third_party/Redot/" + name for name in rah_verify.NOTICES}
        for kind, ref in (("windows", {"export_id": export["export_id"]}), ("source", {"snapshot": snapshot})):
            if kind == "source":
                ref["expected_pack_sha256"] = pack
            receipt = addons_call(client, "project_package", dict(ref, name=kind, verify=True))
            report = receipt["verification"]
            archive = root / (kind + ".zip")
            addons_require(report["status"] == "passed" and report["kind"] == kind and not report["findings"]
                           and report["sha256"] == receipt["sha256"] == rah_verify.digest(archive),
                           "checked delivery receipt differs")
            with zipfile.ZipFile(archive) as z:
                addons_require(set(receipt["added_notices"]) == notices and all(
                    z.read(name) == (portable / "rah/licenses" / Path(name).name).read_bytes() for name in notices),
                    "checked notices differ")
                if kind == "windows":
                    pck, = [name for name in z.namelist() if name.endswith(".pck")]
                    packed = z.read(pck)
                    addons_require(hashlib.sha256(packed).hexdigest() == report["pack_sha256"] == pack,
                                   "delivered pack differs")
                    ordering = parity_order_problems(packed)
                    addons_require(not ordering, "; ".join(ordering))
                else:
                    addons_require(hashlib.sha256(z.read("project.godot")).hexdigest() == saved["files"]["project.godot"],
                                   "source ZIP differs from the saved project settings")
                    rebuild = report["rebuild"]
                    addons_require(rebuild["stage"] == "passed" and rebuild["pack_sha256"] == pack
                                   and report["matched_pack_sha256"] == pack,
                                   "cold source rebuild differs from the exported pack")
        wrong = dict(snapshot=snapshot, name="mismatched", expected_pack_sha256="0" * 64)
        addons_call(client, "project_package", wrong, error="bad_argument")
        addons_call(client, "project_package", dict(wrong, verify=True),
                    error="verification_failed", mentions="pack_mismatch")
        addons_require(not (root / "mismatched.zip").exists(), "mismatched source ZIP was published")
        addons_require(addons_call(client, "project_snapshot")["snapshot"] == snapshot
                       and protocol_snapshot(fixture) == before, "checked delivery changed project files")

        # Reverting settings restores bytes. Restart before asking the exporter for live values.
        edit = addons_call(client, "settings_set", {"key": key, "value": "parity second"})
        undo = addons_call(client, "transaction_revert", {"id": edit["transaction"]["id"]})
        addons_require(undo.get("restart_recommended") is True and addons_call(client, "project_snapshot") == saved,
                       "settings revert missed the saved project or restart recommendation")
    with session(2) as (client, restarted):
        addons_require(restarted["pid"] != initial["pid"] and restarted["project"]["path"] == initial["project"]["path"]
                       and addons_call(client, "project_snapshot") == saved, "restart lost the restored workspace")
        _, restarted_pack = settings_export(client, "restarted")
        addons_require(restarted_pack == pack, "settings revert and restart changed the pack")
    problems.extend(parity_channel_addons(portable / "rah", tmp))
    return problems + parity_channel(portable / "rah", tmp)


PARITY_VRAM_TEXTURE = "vram_varied.png"


def parity_varied_png(size: int = 64) -> bytes:
    """Return an opaque RGB PNG whose every pixel is derived from its position, so blocks differ."""
    import zlib

    def chunk(kind: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    rows = b"".join(b"\0" + bytes(v for x in range(size) for v in
                                  ((x * 7 + y * 3) % 256, (x * x + y * 13) % 256, (x ^ y) * 4 % 256))
                    for y in range(size))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(rows, 9)) + chunk(b"IEND", b""))


def parity_delivery_gpu(cfg: rah_build.Config, tmp: Path) -> list[str]:
    """A GPU-mode S3TC import must ship in the Windows pack and rebuild cold to the same pack."""
    from types import SimpleNamespace
    import base64
    import rah_package
    import rah_verify

    portable = tmp / "portable-gpu"
    for name, source in rah_package.payload(cfg.work).items():
        target = portable / "rah" / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
    fixture = tmp / "delivery-gpu-fixture"
    shutil.copytree(REPO / "tests/fixtures/playtest", fixture)
    before = protocol_snapshot(fixture)
    root = tmp / "checked-gpu"
    root.mkdir()
    # The cold verifier creates another workspace under this session's TEMP.
    data = tmp / "vg"
    client = start_client(SimpleNamespace(work=portable, headless=getattr(cfg, "headless", False)), fixture, data, "vram",
                          mode="gpu", template_config=cfg.path, delivery_root=root)
    try:
        initialize(client)
        info = addons_call(client, "host_info")
        addons_require(info.get("mode") == "gpu", "GPU delivery session did not start in GPU mode")
        workspace = Path(info["project"]["path"]).resolve()
        settings = (workspace / "project.godot").read_bytes()
        path = "res://" + PARITY_VRAM_TEXTURE
        art = parity_varied_png()
        imported = addons_call(client, "asset_import", {"path": path, "base64": base64.b64encode(art).decode("ascii")})
        addons_require(imported.get("transaction") and (workspace / PARITY_VRAM_TEXTURE).read_bytes() == art,
                       "varied texture import differs")
        # A graphical progress dialog can process the dock's queued refresh during the scan.
        # Exercise both new and existing directories. The full editor log is checked below.
        original = protocol_snapshot(workspace)
        target = "res://copies/texture_copy.png"
        for _ in range(2):
            copy = addons_call(client, "file_duplicate", {"path": path, "to": target})
            listed = addons_call(client, "file_list", {"pattern": "texture_copy.*"})["files"]
            addons_require([(f["path"], f.get("import_valid")) for f in listed] == [(target, True)],
                           "GPU copy did not index exactly one imported texture")
            addons_call(client, "transaction_revert", {"id": copy["transaction"]["id"]})
            addons_require(not addons_call(client, "file_list", {"pattern": "texture_copy.*"})["files"]
                           and protocol_snapshot(workspace) == original, "GPU copy revert left files or index entries")
        # VRAM compressed, with 3D detection off so nothing else changes the mode on first use.
        addons_call(client, "import_set_options", {"path": path, "options": {"compress/mode": 2,
                                                                              "detect_3d/compress_to": 0}})
        meta = (workspace / (PARITY_VRAM_TEXTURE + ".import")).read_text(encoding="utf-8")
        addons_require(re.search(r"^compress/mode=2$", meta, re.M) and re.search(r"^detect_3d/compress_to=0$", meta, re.M)
                       and re.search(r'^importer="texture"$', meta, re.M), "persisted import is not VRAM compressed")
        ctex = re.findall(r"\.godot/imported/" + re.escape(PARITY_VRAM_TEXTURE) + r"-[0-9a-f]+\.s3tc\.ctex", meta)
        addons_require(len(set(ctex)) == 1, "persisted import lacks exactly one S3TC destination")
        stored, = set(ctex)
        addons_require((workspace / stored).is_file(), "S3TC texture was not imported")
        saved = addons_call(client, "project_snapshot")
        snapshot = saved["snapshot"]
        addons_require(any(str(name).endswith(PARITY_VRAM_TEXTURE) for name in saved["files"]),
                       "snapshot lacks the varied texture")
        export = addons_call(client, "project_export", {"preset": PARITY_PRESET})
        addons_require(export.get("template") == {"source": "official"} and not export["errors"]
                       and not export["warnings"], "GPU texture export differs")
        pack, = [f["sha256"] for f in export["files"] if f["name"].endswith(".pck")]
        for kind, ref in (("windows", {"export_id": export["export_id"]}),
                          ("source", {"snapshot": snapshot, "expected_pack_sha256": pack})):
            receipt = addons_call(client, "project_package", dict(ref, name="gpu-" + kind, verify=True))
            report = receipt["verification"]
            archive = root / ("gpu-" + kind + ".zip")
            addons_require(report["status"] == "passed" and report["kind"] == kind and not report["findings"]
                           and report["sha256"] == receipt["sha256"] == rah_verify.digest(archive),
                           "checked GPU delivery receipt differs")
            if kind == "windows":
                with zipfile.ZipFile(archive) as z:
                    pck, = [name for name in z.namelist() if name.endswith(".pck")]
                    packed = z.read(pck)
                addons_require(hashlib.sha256(packed).hexdigest() == report["pack_sha256"] == pack,
                               "delivered GPU pack differs")
                addons_require(not parity_order_problems(packed, texture=stored), "Windows pack lacks the S3TC payload")
            else:
                rebuild = report["rebuild"]
                addons_require(rebuild["stage"] == "passed" and rebuild["pack_sha256"] == pack
                               and report["matched_pack_sha256"] == pack,
                               "cold source rebuild differs from the GPU-imported pack")
        addons_require((workspace / "project.godot").read_bytes() == settings,
                       "saved VRAM compression setting changed")
        addons_require(addons_call(client, "project_snapshot")["snapshot"] == snapshot
                       and protocol_snapshot(fixture) == before, "GPU delivery changed project files")
    finally:
        addons_require(client.close() == 0, "GPU delivery shutdown failed")
    return parity_sandbox_diagnostics(data, client.stderr)


def gate_parity(cfg: rah_build.Config, tmp: Path) -> None:
    import rah_templates

    headless = getattr(cfg, "headless", False)
    if headless:
        print("[SKIP] parity/gpu-delivery: --headless omits graphical texture import, revert and S3TC rebuild", flush=True)
    supplied = rah_templates.inputs(cfg)
    if supplied is None:
        record("parity", False, "not run: inputs missing ([templates] tpz and sha512 in the local configuration)")
        return
    try:
        with zipfile.ZipFile(supplied[0]) as archive:
            version = rah_templates.archive_version(archive)
    except (OSError, zipfile.BadZipFile, rah_templates.TemplateError):
        record("parity", False, "not run: templates archive unreadable")
        return
    problems = parity_refusals(cfg, tmp, version)
    problems.extend(parity_export_run(cfg, tmp, supplied))
    problems.extend(parity_extension_run(cfg, tmp, supplied))
    problems.extend(parity_groups(cfg, tmp, supplied))
    problems.extend(parity_collision(cfg, tmp, supplied))
    problems.extend(parity_delivery(cfg, tmp))
    if headless:
        rebuilt = "headless cold rebuild with padded script paths"
    else:
        problems.extend(parity_delivery_gpu(cfg, tmp))
        rebuilt = "GPU-imported S3TC texture rebuilt cold to the same pack"
    record("parity", not problems, "; ".join(dict.fromkeys(problems)) if problems else
           "contained exports, repeatable settings exports, physics frame timing at equal and mixed render rates, generated collision, "
           "baked navigation detour and disconnected island, imported clip playback on real bones, active audio at exit, "
           f"checked delivery, {rebuilt}, add-on deferral, channel upgrade and rollback, refusals, multiplayer checks, "
           "exit code and logged outcome of the official template match the data-mode run")
