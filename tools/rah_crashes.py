"""Conservative stock crash identification; never infer E21 from an exit code."""

from __future__ import annotations

import configparser
from dataclasses import dataclass
from pathlib import Path
import re

KNOWN_CRASHES = Path(__file__).resolve().parents[1] / "engine/known_crashes.cfg"
AV_CODES = (0xc0000005, 0xc0000005 - 2**32)
FRAME = re.compile(r"(?m)^\s*\[\d+\]\s+(.+)$")


def _frames(text: str) -> tuple[str, ...]:
    return tuple(frame.strip() for frame in FRAME.findall(text))


def _functions(frames) -> tuple[str, ...]:
    return tuple(re.sub(r" \([^()]*:\d+\)$", "", frame) for frame in frames)


def symbol_env(exe: str, env: dict) -> dict:
    """DbgHelp needs an explicit search path when the PDB reference is a basename."""
    binary = Path(exe)
    if not binary.with_suffix(".pdb").is_file():
        return env
    result = dict(env)
    result["_NT_SYMBOL_PATH"] = str(binary.resolve().parent)
    result.pop("_NT_ALT_SYMBOL_PATH", None)
    return result


@dataclass(frozen=True)
class Crash:
    kind: str
    signature: str = ""
    frames: tuple[str, ...] = ()
    post_quit: bool = False


def addon_identity(project: Path, addons: tuple[str, ...] = ()) -> tuple[tuple[str, ...], tuple[str, ...]]:
    """Identify only this project's add-on paths and declared native libraries."""
    root = project / "addons"
    folders = [root / name for name in addons] if addons else list(root.iterdir()) if root.is_dir() else []
    paths, libraries = [], []
    for folder in folders:
        paths.append("addons/" + folder.name + "/")
        for extension in folder.rglob("*.gdextension"):
            text = extension.read_text(encoding="utf-8")
            for library in re.findall(r'(?m)^\s*[^;#\s][^=\n]*=\s*"([^"\n]+\.(?:dll|so|dylib))"', text):
                libraries.append(library.replace("\\", "/").rsplit("/", 1)[-1])
    return tuple(paths), tuple(libraries)


def classify(output: str, quit_end: int | None, *, addon_paths=(), addon_libraries=()) -> Crash:
    """Parse the crash handler's numbered frames, not arbitrary diagnostic text.

    The marker and crash header must share an ordered captured stream. Partial,
    unsymbolized and unrecognized traces fail closed. Add-on frames take priority
    over engine signatures, including when both appear in a trace.

    A fault inside the handler restarts it: the first handler's output stops
    before its trace ends, and a second header carries the nested trace. That
    trace is identified only through an observed reentry prefix, and any frames
    the first handler printed must start the original call path below it.
    """
    headers = list(re.finditer(r"(?m)^CrashHandlerException: Program crashed\s*$", output))
    if not headers:
        return Crash("unknown", post_quit=quit_end is not None)
    start = headers[0].start()
    trace = output[headers[0].end():]
    frames = _frames(trace)
    post_quit = quit_end is not None and start >= quit_end
    if not post_quit:
        return Crash("unknown", frames=frames)
    for frame in frames:
        normalized = frame.replace("\\", "/").lower()
        if (any(path.lower() in normalized for path in addon_paths)
                or any(re.search(r"(?<![\w.-])" + re.escape(lib.lower()) + r"(?![\w.-])", normalized)
                       for lib in addon_libraries)):
            return Crash("addon", frames=frames, post_quit=True)
    final = output[headers[-1].end():]
    final_frames = _frames(final)
    interrupted = output[headers[0].end():headers[-1].start()]
    if (len(headers) > 2 or "-- END OF C++ BACKTRACE --" in interrupted or not final_frames
            or "-- END OF C++ BACKTRACE --" not in final
            or "couldn't map PC" in final_frames[0] or final_frames[0] == "???"):
        return Crash("unknown", frames=frames, post_quit=True)
    config = configparser.ConfigParser(interpolation=None)
    with KNOWN_CRASHES.open(encoding="utf-8") as stream:
        config.read_file(stream)
    # Keep original frames for add-on precedence and reporting. Only an exact,
    # observed handler prefix may be removed from the identifying call path.
    functions = _functions(final_frames)
    reentered = False
    for section in config.sections():
        if not section.startswith("prefix."):
            continue
        prefix = config[section]["frames"].strip().splitlines()
        if len(functions) > len(prefix) and all(re.search(p, f) for p, f in zip(prefix, functions)):
            functions = functions[len(prefix):]
            reentered = True
            break
    if len(headers) == 2:
        partial = _functions(_frames(interrupted))
        if not reentered or functions[:len(partial)] != partial:
            return Crash("unknown", frames=frames, post_quit=True)
    for signature in config.sections():
        if signature.startswith("prefix."):
            continue
        required = config[signature]["frames"].strip().splitlines()
        position = 0
        for pattern in required:
            match = next((i for i in range(position, len(functions)) if re.search(pattern, functions[i])), None)
            if match is None or (position == 0 and match > 7):
                break
            position = match + 1
        else:
            if any("couldn't map PC" in frame or frame == "???" for frame in functions[:position]):
                continue
            return Crash(config[signature]["defect"], signature, frames, True)
    return Crash("unknown", frames=frames, post_quit=True)
