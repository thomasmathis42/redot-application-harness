#!/usr/bin/env python3
"""Build the RAH editor from official Redot source.

Stages (run in this order; each one is skipped if its output is up to date):

  source    Make a checkout of the pinned Redot tag in <work>/src.
  stock     Build stock Redot from that checkout (for API and template comparisons).
  rah       Apply RAH's patch series, run the boundary checker, copy in the RAH module,
            and build the RAH editor.
  launcher  Build the rah launcher.
  reference Build the differential reference editor: stock plus the crash-fix patches
            0001-0003, the test-only friend lines in engine/reference/patches and the
            engine/reference/modules/rah_reference driver module (never modules/rah).
            Not part of the default stage list; see docs/BUILDING.md.

Machine-specific settings (toolchain and dependency paths) come from a local config
file, by default tools/build.local.ini, which is never committed. See
tools/build.example.ini.

Usage:
  python tools/rah_build.py [--config FILE] [stage ...]
"""

from __future__ import annotations

import argparse
import configparser
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "tools"))

import check_boundary  # noqa: E402

# The Redot release this RAH release targets. The commit is checked, so a moved tag fails.
REDOT_TAG = "redot-26.3-stable"
REDOT_COMMIT = "85e5203945af15755dd2f66cb6fdf7545fd88c0b"
REDOT_REMOTE = "https://github.com/Redot-Engine/redot-engine.git"

PATCH_DIR = REPO / "engine" / "patches" / REDOT_TAG
MODULES_DIR = REPO / "engine" / "modules"
LAUNCHER_DIR = REPO / "launcher"

# The RAH module is copied into the checkout as modules/rah before each RAH build, so every
# source path the compiler sees is relative to the checkout. (Redot's build scripts don't
# accept a checkout on a mapped drive, and custom_modules paths would be absolute.)
MODULE_NAME = "rah"

# The reference build (design, section 14): stock plus the crash-fix patches, three test-only
# friend lines and a driver module. Nothing under engine/reference is part of the RAH series.
REFERENCE_DIR = REPO / "engine" / "reference"
REFERENCE_PATCH_DIR = REFERENCE_DIR / "patches"
REFERENCE_MODULES_DIR = REFERENCE_DIR / "modules"
REFERENCE_MODULE_NAME = "rah_reference"
# The patches from the RAH series the reference build also carries (owner decision 1,
# 2026-10-25): the shutdown crash fixes, which change no saved file.
REFERENCE_BASE_PATCHES = ("0001-", "0002-", "0003-")


def log(msg: str) -> None:
    print(f"[rah_build] {msg}", flush=True)


def fail(msg: str) -> None:
    print(f"[rah_build] ERROR: {msg}", file=sys.stderr, flush=True)
    sys.exit(1)


def run(cmd: list[str], cwd: Path | str | None = None, env: dict | None = None, log_file: Path | None = None) -> None:
    log("running: " + " ".join(str(c) for c in cmd[:6]) + (" ..." if len(cmd) > 6 else ""))
    if log_file:
        with open(log_file, "w", encoding="utf-8", errors="replace") as f:
            proc = subprocess.run(cmd, cwd=cwd, env=env, stdout=f, stderr=subprocess.STDOUT)
    else:
        proc = subprocess.run(cmd, cwd=cwd, env=env)
    if proc.returncode != 0:
        fail(f"command failed with exit code {proc.returncode}" + (f"; see {log_file.name}" if log_file else ""))


def git(*args: str, cwd: Path) -> str:
    return subprocess.run(["git", *args], cwd=cwd, check=True, capture_output=True, text=True).stdout.strip()


class Config:
    def __init__(self, path: Path):
        if not path.exists():
            fail(f"config file not found: {path.name} (copy tools/build.example.ini to tools/build.local.ini)")
        cp = configparser.ConfigParser()
        cp.read(path, encoding="utf-8")
        self.path = path.resolve()
        self.cp = cp
        self.work = Path(self.get("paths", "work"))
        self.redot_source = self.get("paths", "redot_source", "")
        self.jobs = self.get("build", "jobs", str(max(1, (os.cpu_count() or 2) - 2)))
        # Optional SCons object cache shared by the stock, rah and reference stages (owner
        # decision 6). Off unless set; it only speeds up rebuilds when stages alternate.
        self.cache_path = self.get("build", "cache_path", "")
        self.portable = cp.getboolean("build", "portable", fallback=False)

    def get(self, section: str, key: str, default: str | None = None) -> str:
        if self.cp.has_option(section, key):
            return self.cp.get(section, key)
        if default is None:
            fail(f"missing [{section}] {key} in config")
        return default


# --- Windows toolchain -----------------------------------------------------------------


def msvc_env(cfg: Config) -> dict:
    """Return our environment with the variables VsDevCmd sets up merged in."""
    vsdevcmd = cfg.get("windows", "vsdevcmd")
    proc = subprocess.run(
        f'cmd /d /s /c ""{vsdevcmd}" -no_logo -arch=x64 -host_arch=x64 >nul && set"',
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        fail(f"VsDevCmd failed with exit code {proc.returncode}")
    # Windows names are case-insensitive; normalise every name, including PATH.
    env = {k.upper(): v for k, v in os.environ.items()}
    for line in proc.stdout.splitlines():
        if "=" in line:
            split = line.find("=", 1)
            if split != -1:
                env[line[:split].upper()] = line[split + 1:]
    if "VCTOOLSVERSION" not in env:
        fail("VsDevCmd did not set up MSVC")
    scons_path = cfg.get("windows", "scons_pythonpath", "")
    if scons_path:
        env["PYTHONPATH"] = scons_path
    return env


def trim_paths(env: dict, root: Path) -> None:
    """Strip the checkout's location from __FILE__ strings.

    MSVC reads extra options from the CL variable, which (unlike SCons's ccflags) can hold
    a quoted path with spaces. A backslash before the closing quote must be doubled.

    SCons doesn't track environment variables in its build signatures, so changing this
    flag needs a clean rebuild (delete <work>/src/bin/obj)."""
    env["CL"] = (env.get("CL", "") + f' /d1trimfile:"{root}\\\\"').strip()


def scons_args(cfg: Config, extra: list[str]) -> list[str]:
    args = [
        sys.executable, "-m", "SCons", "-Q", "-k", f"-j{cfg.jobs}",
        "platform=windows", "target=editor", "arch=x86_64",
        "use_mingw=no", f"msvc_version={cfg.get('windows', 'msvc_version', '14.5')}",
        "windows_subsystem=gui", "debug_symbols=no",
    ]
    # Pass CL (set by trim_paths) through to the compiler. SCons drops it otherwise.
    if cfg.portable:
        return args + ["import_env_vars=CL", "silence_msvc=no", "tests=no", "d3d12=no",
                       "accesskit=no", "module_openxr_enabled=no"] + extra
    args += ["tests=yes", "d3d12=yes", "import_env_vars=CL"]
    for key in ("angle_libs", "accesskit_sdk_path", "mesa_libs", "agility_sdk_path"):
        value = cfg.get("windows", key, "")
        if value:
            args.append(f"{key}={value}")
    if cfg.cache_path:
        args.append(f"cache_path={cfg.cache_path}")
    return args + extra


# SCons options whose values are machine paths; recorded as placeholders in build.json.
PATH_OPTIONS = ("angle_libs", "accesskit_sdk_path", "mesa_libs", "agility_sdk_path", "cache_path")


# --- Stages ----------------------------------------------------------------------------


def stage_source(cfg: Config) -> Path:
    src = cfg.work / "src"
    cfg.work.mkdir(parents=True, exist_ok=True)
    if not src.exists():
        if cfg.redot_source:
            log("cloning the pinned tag from the local Redot clone (shared objects)")
            run(["git", "clone", "-q", "--shared", "--no-checkout", cfg.redot_source, str(src)])
        else:
            log("cloning the pinned tag from the official repository")
            run(["git", "clone", "-q", "--no-checkout", "--filter=blob:none", REDOT_REMOTE, str(src)])
        run(["git", "checkout", "-q", "--detach", REDOT_COMMIT], cwd=src)
    head = git("rev-parse", "HEAD", cwd=src)
    if head != REDOT_COMMIT:
        fail(f"source is at {head[:10]}, expected {REDOT_TAG} ({REDOT_COMMIT[:10]})")
    return src


def reset_source(src: Path) -> None:
    """Return the checkout to the pinned commit with no changes. Build outputs are kept."""
    run(["git", "checkout", "-q", "--detach", REDOT_COMMIT], cwd=src)
    run(["git", "reset", "-q", "--hard", REDOT_COMMIT], cwd=src)
    # Remove files added by earlier patch runs. Without -x, git keeps ignored files, which
    # covers every build output and cache. modules/rah is managed by sync_module.
    run(["git", "clean", "-q", "-f", "-d", "-e", f"modules/{MODULE_NAME}/"], cwd=src)


def is_module_source(f: Path) -> bool:
    return f.is_file() and f.suffix not in (".obj", ".o", ".pyc") and ".gen." not in f.name and "__pycache__" not in f.parts


def sync_module(src: Path, source: Path = MODULES_DIR / MODULE_NAME, name: str = MODULE_NAME,
                with_guide: bool = True) -> None:
    """Copy a module folder into the checkout as modules/<name>, removing files that no
    longer exist. The default is engine/modules/rah with the embedded guide."""
    dest = src / "modules" / name
    is_source = is_module_source

    wanted = set()
    for f in source.rglob("*"):
        if is_source(f):
            rel = f.relative_to(source)
            wanted.add(rel)
            target = dest / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            if not target.exists() or target.read_bytes() != f.read_bytes():
                shutil.copy2(f, target)
    if with_guide:
        guide = dest / "data" / "guide.md"
        wanted.add(Path("data/guide.md"))
        guide.parent.mkdir(parents=True, exist_ok=True)
        guide_bytes = (REPO / "skill" / "guide.md").read_bytes()
        if not guide.exists() or guide.read_bytes() != guide_bytes:
            guide.write_bytes(guide_bytes)
    if dest.exists():
        for f in dest.rglob("*"):
            if is_source(f) and f.relative_to(dest) not in wanted:
                f.unlink()


EDITOR_EXE = "redot.windows.editor.x86_64.exe"
CONSOLE_EXE = "redot.windows.editor.x86_64.console.exe"
# Dependencies copied by the Windows platform build, when enabled and present.
DEPENDENCY_DLLS = ("D3D12Core.dll", "d3d12SDKLayers.dll", "WinPixEventRuntime.dll")


STOCK_SYMBOL_ARGS = ["debug_symbols=yes", "linkflags=/PDBALTPATH:%_PDB%"]
STOCK_PDBS = tuple(str(Path(n).with_suffix(".pdb")) for n in (EDITOR_EXE, CONSOLE_EXE))


def bin_manifest(src: Path, *, symbols: bool = False) -> list[str]:
    return ([EDITOR_EXE, CONSOLE_EXE] + (list(STOCK_PDBS) if symbols else [])
            + [n for n in DEPENDENCY_DLLS if (src / "bin" / n).is_file()])


def artifact_hashes(folder: Path, names: list[str]) -> dict[str, str]:
    hashes = {}
    for name in names:
        with (folder / name).open("rb") as f:
            hashes[name] = hashlib.file_digest(f, "sha256").hexdigest()
    return hashes


def copy_bins(src: Path, dest: Path, keep: tuple[str, ...] = (), *, symbols: bool = False) -> dict[str, str]:
    names = bin_manifest(src, symbols=symbols)
    # Verify the complete input before removing the previous output.
    hashes = artifact_hashes(src / "bin", names)
    dest.mkdir(parents=True, exist_ok=True)
    for f in dest.iterdir():
        if f.name in keep:
            continue  # Built by another stage into the same folder (the launcher).
        if f.is_dir() and not f.is_symlink():
            shutil.rmtree(f)
        else:
            f.unlink()
    for name in names:
        shutil.copy2(src / "bin" / name, dest / name)
    if artifact_hashes(dest, names) != hashes:
        fail("artifact copy verification failed")
    return hashes


def build_fingerprint(cfg: Config, env: dict, extra: list[str] | None = None) -> dict:
    args = scons_args(cfg, extra or [])
    # Keep option names/values reviewable without recording executable/dependency paths.
    safe_args = ["<python>"] + [
        a.split("=", 1)[0] + "=<dependency>" if a.split("=", 1)[0] in PATH_OPTIONS else a
        for a in args[1:]
    ]
    return {"tag": REDOT_TAG, "commit": REDOT_COMMIT, "scons_arguments": safe_args,
            "scons_arguments_sha256": hashlib.sha256(json.dumps(args).encode()).hexdigest(),
            "toolchain_version": env["VCTOOLSVERSION"]}


def stock_current(out: Path, src: Path, fingerprint: dict) -> bool:
    try:
        marker = json.loads((out / "build.json").read_text(encoding="utf-8"))
        if not isinstance(marker, dict):
            return False
        names = bin_manifest(src, symbols=True)
        return (marker.get("fingerprint") == fingerprint
                and set(p.name for p in out.iterdir()) == set(names) | {"build.json"}
                and marker.get("artifacts") == artifact_hashes(out, names))
    except (OSError, ValueError, TypeError):
        return False


def stage_stock(cfg: Config, src: Path) -> None:
    out = cfg.work / "stock"
    marker = out / "build.json"
    env = msvc_env(cfg)
    fingerprint = build_fingerprint(cfg, env, STOCK_SYMBOL_ARGS)
    if stock_current(out, src, fingerprint):
        log("stock build is up to date")
        return
    reset_source(src)
    shutil.rmtree(src / "modules" / MODULE_NAME, ignore_errors=True)
    trim_paths(env, src)
    # MSVC emits separate PDBs; retain them beside the executables for DbgHelp.
    # Only symbols change: editor optimization, features and __FILE__ trimming stay.
    run(scons_args(cfg, STOCK_SYMBOL_ARGS), cwd=src, env=env, log_file=cfg.work / "stock-build.log")
    hashes = copy_bins(src, out, symbols=True)
    marker.write_text(json.dumps({"tag": REDOT_TAG, "commit": REDOT_COMMIT,
                                  "fingerprint": fingerprint, "artifacts": hashes}), encoding="utf-8")
    log("stock build done")


def patch_series_hash() -> str:
    h = hashlib.sha256()
    for p in sorted(PATCH_DIR.glob("*.patch")):
        h.update(p.name.encode())
        h.update(p.read_bytes().replace(b"\r\n", b"\n"))
    return h.hexdigest()[:16]


def apply_patches(src: Path, patches: list[Path] | None = None) -> None:
    if patches is None:
        patches = sorted(PATCH_DIR.glob("*.patch"))
    log(f"applying {len(patches)} patch(es)")
    for p in patches:
        check = subprocess.run(["git", "apply", "--check", "--whitespace=nowarn", str(p)], cwd=src,
                               capture_output=True, text=True)
        if check.returncode != 0:
            fail(f"patch does not apply cleanly: {p.name}\n{check.stderr}")
        run(["git", "apply", "--whitespace=nowarn", str(p)], cwd=src)


def editor_marker(hashes: dict[str, str]) -> dict:
    module = MODULES_DIR / MODULE_NAME
    sources = sorted(f.relative_to(REPO).as_posix() for f in module.rglob("*") if is_module_source(f))
    inputs = artifact_hashes(REPO, sources + ["skill/guide.md"])
    return {"tag": REDOT_TAG, "commit": REDOT_COMMIT, "patch_series": patch_series_hash(),
            "module": hashlib.sha256(json.dumps(inputs, sort_keys=True).encode()).hexdigest(), "editor": hashes}


def launcher_marker(out: Path) -> dict:
    return {**artifact_hashes(LAUNCHER_DIR, ["rah_launcher.cpp", "rah_json.h"]), **artifact_hashes(out, ["rah.exe"])}


def portable_blender_lookup(src: Path) -> None:
    """Use the guest's program directories instead of embedding drive paths."""
    file = src / "modules/gltf/editor/editor_scene_importer_blend.cpp"
    text = file.read_text(encoding="utf-8")
    start = "#elif defined(WINDOWS_ENABLED)\n\tVector<String> find_paths = {"
    end = "\n\t{\n\t\tchar blender_opener_path[MAX_PATH];"
    before, sep, rest = text.partition(start)
    paths, stop, after = rest.partition(end)
    if not sep or not stop or paths.count("Blender Foundation") != 2:
        fail("unexpected Blender lookup in pinned editor")
    lookup = """#elif defined(WINDOWS_ENABLED)
\tVector<String> find_paths;
\tfor (const char *variable : { "ProgramFiles", "ProgramFiles(x86)" }) {
\t\tconst String directory = OS::get_singleton()->get_environment(variable);
\t\tif (directory.is_absolute_path()) {
\t\t\tfind_paths.push_back(directory.path_join("Blender Foundation/blender.exe"));
\t\t}
\t}"""
    file.write_text(before + lookup + end + after, encoding="utf-8", newline="\n")


def stage_rah(cfg: Config, src: Path) -> None:
    marker = editor_marker({})
    reset_source(src)
    apply_patches(src)
    if cfg.portable:
        portable_blender_lookup(src)
    report = check_boundary.check(src, REDOT_COMMIT)
    if report:
        fail("boundary check failed:\n" + "\n".join(report))
    log("boundary check passed")
    sync_module(src)
    env = msvc_env(cfg)
    trim_paths(env, src)
    env["RAH_PATCH_SERIES_HASH"] = marker["patch_series"]
    env["RAH_REDOT_TAG"] = REDOT_TAG
    env["RAH_MODULE_HASH"] = marker["module"]
    run(scons_args(cfg, []), cwd=src, env=env, log_file=cfg.work / "rah-build.log")
    if editor_marker({}) != marker:
        fail("RAH inputs changed during compilation. Build the editor again.")
    marker["editor"] = copy_bins(src, cfg.work / "rah", keep=("rah.exe",))
    (cfg.work / "rah" / "build.json").write_text(json.dumps(marker))
    log("RAH build done")


def reference_base_patches() -> list[Path]:
    return [p for p in sorted(PATCH_DIR.glob("*.patch")) if p.name.startswith(REFERENCE_BASE_PATCHES)]


def reference_series_hash() -> str:
    """Hash of everything that makes the reference build differ from stock: the crash-fix
    patches it carries, the friend patch series and the driver module sources."""
    h = hashlib.sha256()
    for p in reference_base_patches() + sorted(REFERENCE_PATCH_DIR.glob("*.patch")):
        h.update(p.name.encode())
        h.update(p.read_bytes().replace(b"\r\n", b"\n"))
    module = REFERENCE_MODULES_DIR / REFERENCE_MODULE_NAME
    for f in sorted(module.rglob("*")):
        if is_module_source(f):
            h.update(f.relative_to(module).as_posix().encode())
            h.update(f.read_bytes().replace(b"\r\n", b"\n"))
    return h.hexdigest()[:16]


def stage_reference(cfg: Config, src: Path) -> None:
    """Build the differential reference editor into <work>/reference (design, section 14).

    Stock source plus patches 0001-0003, the friend lines from engine/reference/patches and
    the rah_reference driver module. modules/rah is never part of this build, and
    modules/rah_reference never enters the stock or RAH builds (reset_source removes it)."""
    out = cfg.work / "reference"
    reset_source(src)
    shutil.rmtree(src / "modules" / MODULE_NAME, ignore_errors=True)
    apply_patches(src, reference_base_patches() + sorted(REFERENCE_PATCH_DIR.glob("*.patch")))
    sync_module(src, REFERENCE_MODULES_DIR / REFERENCE_MODULE_NAME, REFERENCE_MODULE_NAME, with_guide=False)
    env = msvc_env(cfg)
    trim_paths(env, src)
    run(scons_args(cfg, []), cwd=src, env=env, log_file=cfg.work / "reference-build.log")
    hashes = copy_bins(src, out)
    (out / "build.json").write_text(json.dumps(
        {"tag": REDOT_TAG, "commit": REDOT_COMMIT, "reference_series": reference_series_hash(),
         "fingerprint": build_fingerprint(cfg, env), "artifacts": hashes}), encoding="utf-8")
    log("reference build done")


def stage_launcher(cfg: Config) -> None:
    out = cfg.work / "rah"
    out.mkdir(parents=True, exist_ok=True)
    env = msvc_env(cfg)
    obj = cfg.work / "launcher-obj"
    obj.mkdir(exist_ok=True)
    # Compiled from the launcher folder with a relative source path, so __FILE__ holds no
    # machine path.
    cl = shutil.which("cl", path=env["PATH"])
    if not cl:
        fail("cl.exe not found in the MSVC environment")
    run([cl, "/nologo", "/O2", "/EHsc", "/std:c++17", "/W4", "/WX", "/utf-8", "/DUNICODE", "/D_UNICODE",
         f"/Fo{obj}\\", f"/Fe{out / 'rah.exe'}", "rah_launcher.cpp", "ws2_32.lib", "bcrypt.lib", "shell32.lib"],
        cwd=LAUNCHER_DIR, env=env, log_file=cfg.work / "launcher-build.log")
    marker = out / "build.json"
    if marker.is_file():
        data = json.loads(marker.read_bytes())
        data["launcher"] = launcher_marker(out)
        marker.write_text(json.dumps(data))
    log("launcher build done")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--config", default=str(REPO / "tools" / "build.local.ini"))
    ap.add_argument("stages", nargs="*", default=["source", "stock", "rah", "launcher"])
    a = ap.parse_args()
    if os.name != "nt":
        fail("only Windows (MSVC) builds are implemented so far")
    cfg = Config(Path(a.config))
    src = stage_source(cfg)
    for s in a.stages:
        if s == "source":
            continue
        elif s == "stock":
            stage_stock(cfg, src)
        elif s == "rah":
            stage_rah(cfg, src)
        elif s == "launcher":
            stage_launcher(cfg)
        elif s == "reference":
            stage_reference(cfg, src)
        else:
            fail(f"unknown stage: {s}")


if __name__ == "__main__":
    main()
