#!/usr/bin/env python3
"""Build a native headless Linux x86_64 runner in a new work directory.

Use --prepare-only to stage and check the pinned sources without SCons.
The runtime is under <work-root>/rah, with Python commands in rah/tools.
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys

if __name__ == "__main__":
    sys.dont_write_bytecode = True

import rah_build as build

EDITOR = "redot.linuxbsd.editor.x86_64"
TOOLS = ("rah_run.py", "rah_check.py", "rah_scenarios.py", "rah_diagnose.py", "rah_rules.py",
         "rah_groups.py", "rah_causes.py", "rah_locate.py", "rah_repair.py", "rah_timeline.py", "rah_submission.py",
         "rah_depth.py", "rah_context.py",
         "rah_coverage.py", "rah_boundaries.py", "rah_travel.py", "rah_inputs.py")


def prepare(source: Path, work: Path) -> tuple[Path, dict]:
    if work.is_relative_to(source) or work.is_relative_to(build.REPO):
        build.fail("--work-root must be outside the source and harness checkouts")
    if not (source / ".git").exists() or build.git("rev-parse", "HEAD", cwd=source) != build.REDOT_COMMIT:
        build.fail(f"--source must be a checkout of {build.REDOT_TAG} ({build.REDOT_COMMIT})")
    if build.git("--no-optional-locks", "-c", "core.fsmonitor=false", "status",
                 "--porcelain", "--untracked-files=all", cwd=source):
        build.fail("--source must be clean, including untracked files")

    work.mkdir(parents=True)
    src = work / "src"
    # Copy only the pinned revision, without hard links or a persistent object-store dependency.
    build.run(["git", "clone", "-q", "--no-local", "--no-tags", "--depth=1", "--no-checkout",
               "--", str(source), "src"], cwd=work)
    build.run(["git", "checkout", "-q", "--detach", build.REDOT_COMMIT], cwd=src)
    marker = build.editor_marker({})
    build.apply_patches(src)
    report = build.check_boundary.check(src, build.REDOT_COMMIT)
    if report:
        build.fail("boundary check failed\n" + "\n".join(report))
    build.sync_module(src)
    return src, marker


def compile_runner(src: Path, marker: dict, jobs: int) -> None:
    work = src.parent
    for folder in ("home", "tmp", "cache"):
        (work / folder).mkdir()
    env = dict(os.environ, HOME=str(work / "home"), TMPDIR=str(work / "tmp"),
               XDG_CACHE_HOME=str(work / "cache"), CCACHE_DIR=str(work / "cache" / "ccache"),
               PYTHONDONTWRITEBYTECODE="1", RAH_REDOT_TAG=marker["tag"],
               RAH_PATCH_SERIES_HASH=marker["patch_series"], RAH_MODULE_HASH=marker["module"])
    for name in ("SCONSFLAGS", "SCONS_CACHE", "SCONS_CACHE_LIMIT"):
        env.pop(name, None)
    # SConstruct splits ccflags on whitespace. A compiler response file preserves spaces in paths.
    (work / "paths.rsp").write_text(json.dumps(f"-ffile-prefix-map={src}=.", ensure_ascii=False), encoding="utf-8")
    # Redot validates the project's renderer even with --headless. Keep the renderer
    # choices available while omitting the window systems and desktop services.
    build.run([
        "scons", "-Q", f"-j{jobs}", "platform=linuxbsd", "arch=x86_64", "target=editor",
        "use_llvm=yes", "module_rah_enabled=yes", "tests=no", "debug_symbols=no", "optimize=size", "lto=none",
        "scu_build=yes", "scu_limit=8",
        "x11=no", "wayland=no", "accesskit=no", "dbus=no", "speechd=no", "fontconfig=no",
        "alsa=no", "pulseaudio=no", "sdl=no", "udev=no", "disable_xr=yes", "engine_update_check=no",
        "ccflags=@../paths.rsp", "import_env_vars=HOME,TMPDIR,XDG_CACHE_HOME,CCACHE_DIR",
    ], cwd=src, env=env)
    if build.editor_marker({}) != marker:
        build.fail("RAH inputs changed during compilation")


def stage_runtime(src: Path) -> None:
    out = src.parent / "rah"
    (out / "tools").mkdir(parents=True)
    shutil.copy2(src / "bin" / (EDITOR + ".llvm"), out / EDITOR)
    for name in TOOLS:
        shutil.copy2(build.REPO / "tools" / name, out / "tools" / name)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True, help="clean local Redot checkout")
    parser.add_argument("--work-root", type=Path, required=True, help="new directory outside both checkouts")
    parser.add_argument("--jobs", type=int, default=2, help="parallel SCons jobs (default 2)")
    parser.add_argument("--prepare-only", action="store_true", help="stop after patch and module staging")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if not args.prepare_only and (sys.platform != "linux" or platform.machine() != "x86_64"):
        parser.error("compilation requires native Linux x86_64")
    if args.work_root.exists() or args.work_root.is_symlink():
        parser.error("--work-root must be a new directory")
    try:
        src, marker = prepare(args.source.resolve(strict=True), args.work_root.resolve())
        if args.prepare_only:
            build.log("Linux sources prepared in src")
            return
        compile_runner(src, marker, args.jobs)
        stage_runtime(src)
        build.log(f"Linux runtime ready in rah (use --redot rah/{EDITOR})")
    except (OSError, subprocess.CalledProcessError) as exc:
        build.fail(str(exc))


if __name__ == "__main__":
    # A caller's Git work tree or index must never redirect checkout or patch writes.
    for key in ("GIT_DIR", "GIT_COMMON_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_OBJECT_DIRECTORY",
                "GIT_ALTERNATE_OBJECT_DIRECTORIES"):
        os.environ.pop(key, None)
    os.environ.update(GIT_ALLOW_PROTOCOL="file", GIT_NO_LAZY_FETCH="1", GIT_NO_REPLACE_OBJECTS="1")
    main()
