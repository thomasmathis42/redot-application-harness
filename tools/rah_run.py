"""Run bounded JSON plans on disposable copies of a trusted, playable project."""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import math
import os
from pathlib import Path
import secrets
import shutil
import stat
import subprocess
import sys
import tempfile
import time

if __name__ == "__main__":
    sys.dont_write_bytecode = True
    if getattr(sys.flags, "safe_path", sys.flags.isolated):
        sys.path.insert(0, str(Path(__file__).resolve().parent))

from rah_timeline import TimelineError, check_probes, normalize, player_frame, player_seconds

MAX_PLAN = 1 << 20
MAX_OUTPUT = 16 << 20
FIELDS = {"duration", "fps", "timeline", "until", "probes", "view_3d", "physics_3d", "motion_3d", "discover"}
SAMPLES = {"view_3d": "views_3d", "physics_3d": "physics_3d", "motion_3d": "motion_3d", "call": "calls"}


def failure(code, message):
    return {"ok": False, "error": {"code": code, "message": message}}


def bad_argument(exc):
    result = failure("bad_argument", str(exc))
    if isinstance(exc, TimelineError):
        result["error"]["details"] = exc.details
    return result


def load_request(raw):
    def unique_fields(pairs):
        obj = {}
        for key, value in pairs:
            if key in obj:
                name = key if key.isidentifier() and len(key) <= 64 else "<key>"
                raise ValueError(f"duplicate JSON field: {name}")
            obj[key] = value
        return obj

    if len(raw) > 32 * MAX_PLAN:
        raise ValueError("input exceeds 32 MiB")
    try:
        return json.loads(raw, object_pairs_hook=unique_fields)
    except json.JSONDecodeError as exc:
        raise ValueError(f"invalid JSON at line {exc.lineno}, column {exc.colno}: {exc.msg}. "
                         "Use double quotes for keys and strings.") from exc


def physics_rate(project):
    """Read plain project settings. The player's actual rate is checked after a tick replay."""
    hz = 60
    for name in ("project.godot", "override.cfg"):
        path = project / name
        if not path.is_file():
            continue
        copy_filter(project, [name])
        section = ""
        for line in path.read_text(encoding="utf-8-sig").splitlines():
            line = line.partition(";")[0].strip()
            if line.startswith("[") and line.endswith("]"):
                section = line[1:-1].strip() + "/"
                continue
            key, sep, value = line.partition("=")
            setting = section + key.strip()
            if sep and setting.startswith("physics/common/physics_ticks_per_second."):
                return None  # Only the player knows which feature overrides apply.
            if sep and setting == "physics/common/physics_ticks_per_second":
                value = value.strip()
                if not value.isdecimal() or not 1 <= int(value) <= 2147483647:
                    raise ValueError("physics_ticks_per_second must be a positive integer")
                hz = int(value)
    return hz


def preflight(project, plans):
    """Validate the entire batch before copying a project or starting a player."""
    hz = physics_rate(project)
    normalized = []
    timed = False
    for i, plan in enumerate(plans):
        try:
            _, _, duration = prepare(plan)
            converted = normalize(plan, hz)
            check_probes(plan.get("probes", []), duration, hz)
            if any("tick" in event for event in plan.get("timeline", [])):
                timed = True
                prepare(converted)
            normalized.append(converted)
        except TimelineError as exc:
            exc.details["plan"] = i
            exc.args = (f"plan-{i}: {exc}",)
            raise
        except ValueError as exc:
            raise ValueError(f"plan-{i}: {exc}") from exc
    return normalized, hz if timed else None


def prepare(plan):
    if not isinstance(plan, dict):
        raise ValueError("expected a plan object")
    unknown = plan.keys() - FIELDS
    if unknown:
        raise ValueError("unsupported offline fields: " + ", ".join(sorted(unknown)))
    fps, duration = plan.get("fps", 60), plan.get("duration", 5)
    if type(plan.get("discover", False)) is not bool:
        raise ValueError("discover must be a boolean")
    if type(fps) is not int or not 1 <= fps <= 1000:
        raise ValueError("fps must be an integer from 1 to 1000")
    if type(duration) not in (int, float) or not 0.000001 <= duration <= 600:
        raise ValueError("duration must be positive and at most 600 seconds")
    data = json.dumps(dict(plan, fps=fps), allow_nan=False, separators=(",", ":")).encode()
    if len(data) > MAX_PLAN:
        raise ValueError("plan exceeds 1 MiB")
    return data, fps, duration


def simple_plan(plan):
    if not isinstance(plan, dict) or plan.keys() - {"duration", "fps", "timeline", "probes"}:
        return False
    events, probes = plan.get("timeline", []), plan.get("probes", [])
    return (isinstance(events, list) and isinstance(probes, list)
            and all(isinstance(e, dict) and {"t", "action"} <= e.keys() <= {"t", "action", "pressed", "strength"}
                    for e in events)
            and all(isinstance(p, dict) and "path" in p and p.keys() <= {"path", "every", "at"} for p in probes))


def finite_number(text):
    value = float(text)
    if not math.isfinite(value):
        raise ValueError("non-finite player record")
    return value


def player_records(output, prefix):
    decoder = json.JSONDecoder(parse_float=finite_number, parse_constant=finite_number)
    for line in output.split(b"\n"):
        if not line.startswith(prefix):
            line = line.lstrip()
            if line.startswith((b"WARNING:", b"USER WARNING:")):
                yield None, ("console_warnings", line.decode("utf8", "replace").strip())
            elif line.startswith((b"ERROR:", b"SCRIPT ERROR:", b"SHADER ERROR:", b"USER ERROR:")):
                yield None, ("console_errors", line.decode("utf8", "replace").strip())
            continue
        record = decoder.decode(line[len(prefix):].decode("utf8"))
        if not isinstance(record, list) or len(record) != 2 or not isinstance(record[0], str):
            raise ValueError("malformed player record")
        yield record


def decode(output, prefix, code, fps):
    """Require a complete exchange, including diagnostics emitted during shutdown."""
    return decode_records(player_records(output, prefix), code, fps)


def decode_records(records, code, fps):
    probes = {}
    result = {"exit_code": code, "fps": fps, "errors": [], "warnings": [], "calls": []}
    configured = False
    terminal = None
    for kind, row in records:
        if kind is None:
            key, message = row
            result.setdefault(key, []).append(message)
            continue
        if isinstance(row, dict) and row.get("encoder_truncated"):
            result["encoder_truncated"] = True
        if kind == "diagnostic":
            rows = result["warnings" if row["warning"] else "errors"]
            if len(rows) < 1000:
                rows.append(row)
            else:
                result["truncated"] = True
        elif terminal:
            raise ValueError("unexpected record after run end")
        elif kind == "physics_fps" and "physics_fps" not in result:
            result["physics_fps"] = row
        elif kind == "configured" and not configured:
            configured = True
        elif kind == "probe":
            if len(probes) < 20000 or row["frame"] in probes:
                probes.setdefault(row["frame"], row)["values"].update(row["values"])
            else:
                result["truncated"] = True
        elif kind in SAMPLES:
            result.setdefault(SAMPLES[kind], []).append(row)
        elif kind in ("finished", "exiting", "invalid"):
            terminal = kind
            if kind == "invalid":
                result["error"] = row
            else:
                result.update(row)
                result.pop("batch_index", None)
                result.pop("batch_size", None)
                if kind == "exiting":
                    result["ended_by"] = "exited"
        elif kind in ("game_tools", "catalog"):
            result[kind] = row
        elif kind != "focus":
            raise ValueError("unexpected player record")
    if not terminal or (terminal != "invalid" and not (configured and result.get("physics_fps"))):
        result["error"] = {"code": "incomplete", "message": "expected a complete RAH player run"}
    elif terminal != "invalid":
        result["seconds"] = result["frames"] / result["physics_fps"]
    result["probes"] = list(probes.values())
    result["ok"] = not (code or result.get("error") or result["errors"] or result.get("console_errors")
                        or result.get("truncated") or result.get("encoder_truncated"))
    return result


def probe_frames(probe, hz, frames):
    # The player rounds nonnegative sample times to the nearest tick and always samples the last frame.
    if "every" in probe:
        yield from range(0, frames, max(1, player_frame(probe["every"], hz)))
    else:
        yield from sorted({player_frame(t, hz) for t in probe.get("at", [])} - {frames})
    yield frames


def batch_case(records, plan):
    """Consume exactly one clean duration run, leaving the next marker unread."""
    kind, hz = next(records, (None, None))
    if kind != "physics_fps" or type(hz) is not int or hz <= 0:
        raise ValueError("expected physics fps")
    yield kind, hz
    frames = math.ceil(player_seconds(plan.get("duration", 5)) * hz)
    schedule = {p["path"]: probe_frames(p, hz, frames) for p in plan.get("probes", [])}
    configured = tools = False
    last = -1
    for kind, row in records:
        if kind == "configured" and type(row) is int and row == 0:
            configured = True
        elif (kind == "game_tools" and not configured and not tools and isinstance(row, list)
              and all(isinstance(name, str) for name in row)):
            tools = True
        elif kind == "probe":
            frame, values = row["frame"], row["values"]
            if (type(frame) is not int or not last < frame <= frames or (frame and not configured)
                    or type(row["t"]) not in (int, float) or not math.isclose(row["t"], frame / hz)
                    or not isinstance(values, dict) or not values
                    or any(path not in schedule or next(schedule[path], None) != frame for path in values)):
                raise ValueError("invalid batch probe")
            last = frame
        elif kind == "finished":
            if (row.get("ended_by") != "duration" or type(row["frames"]) is not int or row["frames"] != frames
                    or row.keys() - {"frames", "ended_by", "focus", "until_value"}
                    or any(next(times, None) is not None for times in schedule.values())):
                raise ValueError("invalid batch end")
            yield kind, row
            return
        elif kind != "focus" or row is not True:
            raise ValueError("unexpected batch record")
        yield kind, row


def decode_batch(output, prefix, fps, plans):
    records = player_records(output, prefix)
    results = []
    for i, plan in enumerate(plans):
        kind, index = next(records, (None, None))
        if kind != "batch" or type(index) is not int or index != i:
            raise ValueError("missing or out-of-order batch marker")
        result = decode_records(batch_case(records, plan), 0, fps)
        if not result["ok"]:
            raise ValueError("incomplete batch result")
        result.update(batch_index=i, batch_size=len(plans))
        results.append(result)
    if next(records, None) is not None:
        raise ValueError("unexpected record after batch")
    return results


def copy_filter(directory, names):
    skip = {".git", ".rah_run"}
    for name in set(names) - skip:
        path = Path(directory) / name
        info = path.lstat()
        if getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT or path.is_symlink():
            raise ValueError("project contains a link or reparse point")
    return skip


def run(plan, args, *, batch=False):
    start = time.perf_counter_ns()
    try:
        plans = plan if batch else [plan]
        prepared = [prepare(item) for item in plans]
        data, fps, _ = prepared[0]
        if batch:
            if any(rate != fps for _, rate, _ in prepared):
                return None
            data = b"[" + b",".join(item for item, _, _ in prepared) + b"]"
            if len(data) > 32 * MAX_PLAN:
                return None
        quit_after = sum(math.ceil((duration + 1) * fps) + 2 for _, _, duration in prepared)
        with tempfile.TemporaryDirectory(dir=args.work_root) as temp:
            space = Path(temp)
            copy = space / "project"
            shutil.copytree(args.project, copy, ignore=copy_filter)
            (copy / ".rah_run").mkdir()
            (copy / ".rah_run/plan.json").write_bytes(data)
            env = {k: v for k, v in os.environ.items() if not k.upper().startswith("RAH_")}
            for name in ("APPDATA", "LOCALAPPDATA", "TEMP", "TMP", "TMPDIR", "HOME", "USERPROFILE",
                         "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_STATE_HOME"):
                folder = space / name
                folder.mkdir()
                env[name] = str(folder)
            if os.name == "nt":
                env["HOMEDRIVE"], env["HOMEPATH"] = os.path.splitdrive(env["USERPROFILE"])
            env["RAH_DENY"] = os.environ.get("RAH_DENY", "")
            env["RAH_RECORD_ID"] = secrets.token_hex(16)
            prefix = ("RAH_OFFLINE_" + env["RAH_RECORD_ID"] + " ").encode()
            cmd = [str(args.redot), "--headless", "--single-window", "--path", str(copy), "--audio-driver", "Dummy",
                   "--fixed-fps", str(fps), "--quit-after", str(quit_after),
                   "--skip-breakpoints", "--ignore-error-breaks", "--remote-debug", "rah-offline://",
                   "--main-loop", "RAHGameTree", "--rah-offline"]
            launch = time.perf_counter_ns()
            with tempfile.TemporaryFile(dir=space) as log:
                process = subprocess.run(cmd, cwd=copy, env=env, stdin=subprocess.DEVNULL, stdout=log,
                                         stderr=subprocess.STDOUT, timeout=args.timeout * len(plans),
                                         creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
                end = time.perf_counter_ns()
                log.seek(0)
                output = log.read(MAX_OUTPUT + 1)
            if len(output) > MAX_OUTPUT:
                return failure("output_limit", "player output exceeded 16 MiB")
            try:
                if batch:
                    if process.returncode:
                        return None
                    results = decode_batch(output, prefix, fps, plans)
                else:
                    results = [decode(output, prefix, process.returncode, fps)]
            except (ValueError, TypeError, KeyError, AttributeError, OverflowError):
                return failure("invalid_response", "malformed RAH player record")
            # A shared process only gives us amortized preparation and player times.
            for result in results:
                result["timing_ns"] = {"prepare": (launch - start) // len(plans), "player": (end - launch) // len(plans)}
            return results if batch else results[0]
    except subprocess.TimeoutExpired:
        return failure("timeout", "player exceeded wall time limit")
    except OSError:
        return failure("io", "check the RAH executable, project and work directory")
    except (ValueError, RecursionError) as exc:
        return failure("bad_argument", str(exc))


def execute(args, request):
    args.project = args.project.resolve(strict=True)
    args.work_root = args.work_root.resolve(strict=True)
    args.redot = args.redot.resolve(strict=True)
    if args.work_root.is_relative_to(args.project) or args.project.is_relative_to(args.work_root):
        raise ValueError("project and work directory must be separate")
    if not args.work_root.is_dir() or not (args.project / "project.godot").is_file() or not args.redot.is_file():
        raise ValueError("expected a project, work directory and RAH executable")
    single = not isinstance(request, list)
    if not single and not 1 <= len(request) <= 32:
        raise ValueError("supply 1 to 32 plans")
    plans, hz = preflight(args.project, [request] if single else request)
    results = None
    if single:
        results = [run(plans[0], args)]
    elif getattr(args, "persistent", False) and len(plans) > 1 and all(map(simple_plan, plans)):
        results = run(plans, args, batch=True)
    if not isinstance(results, list):
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            results = list(pool.map(lambda item: run(item, args), plans))
    if hz and any(row.get("physics_fps", hz) != hz for row in results):
        raise ValueError(f"player physics rate differs from {hz} Hz. Use t in seconds instead of tick.")
    return results[0] if single else results


def runner_parser(description, *, require_paths=True):
    parser = argparse.ArgumentParser(description=description)
    parser.add_argument("--project", type=Path, required=require_paths)
    parser.add_argument("--work-root", type=Path, required=require_paths)
    editor = "redot.linuxbsd.editor.x86_64" if sys.platform == "linux" else "redot.windows.editor.x86_64.exe"
    parser.add_argument("--redot", type=Path, default=Path(__file__).resolve().parents[1] / editor)
    parser.add_argument("--jobs", type=int, choices=range(1, 5), default=1)
    parser.add_argument("--persistent", action="store_true",
                        help="try one player for compatible plans, retry separately on failure")
    parser.add_argument("--timeout", type=int, default=45, help="wall seconds per plan (1 to 900)")
    return parser


def main():
    args = runner_parser(__doc__).parse_args()
    try:
        if not 1 <= args.timeout <= 900:
            raise ValueError("timeout must be between 1 and 900")
        raw = sys.stdin.buffer.read(32 * MAX_PLAN + 1)
        result = execute(args, load_request(raw))
    except OSError:
        result = failure("io", "check the RAH executable, project and work directory")
    except (ValueError, RecursionError) as exc:
        result = bad_argument(exc)
    print(json.dumps(result, allow_nan=False, separators=(",", ":")))
    return 0 if all(row["ok"] for row in (result if isinstance(result, list) else [result])) else 1


if __name__ == "__main__":
    raise SystemExit(main())
