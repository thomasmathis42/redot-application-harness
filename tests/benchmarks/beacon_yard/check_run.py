"""Check recorded Beacon Yard movement, camera framing or pursuit offline."""

import argparse
import json
import math
import re
from pathlib import Path

from framing import check_framing
from movement import check_movement
from pursuit import check_pursuit


DIAGNOSTIC = re.compile(r"^\s*(?:user )?(?:script |shader |parse )?(?:error|warning|fatal):|"
                        r"ObjectDB instances leaked|resources? still in use at exit", re.I | re.M)


def check_run(result, start, end):
    """Reject incomplete evidence before evaluating a behavior."""
    if (not isinstance(result, dict) or result.get("ended_by") != "duration"
            or type(result.get("exit_code")) is not int or result["exit_code"] != 0):
        return ["expected a clean duration run"]
    if result.get("errors") != [] or result.get("warnings") != [] or any(
        result.get(key) for key in ("missing_probes", "encoder_truncated", "truncated", "log_truncated")
    ):
        return ["run diagnostics or incomplete evidence"]
    log = result.get("log")
    if not isinstance(log, list) or any(not isinstance(line, str) or DIAGNOSTIC.search(line) for line in log):
        return ["invalid log or engine diagnostics in the run log"]
    frames, fps = result.get("frames"), result.get("physics_fps")
    if (any(type(n) is not int for n in (frames, fps, start, end))
            or fps <= 0 or not 0 <= start < end <= frames):
        return ["invalid physics clock or check window"]
    for name in ("motion_3d", "physics_3d", "views_3d"):
        samples = result.get(name, [])
        if not isinstance(samples, list):
            return [f"invalid {name} samples"]
        for row in samples:
            if (not isinstance(row, dict) or type(row.get("frame")) is not int or not 0 <= row["frame"] <= frames
                    or type(row.get("t")) not in (int, float) or not math.isclose(row["t"], row["frame"] / fps, abs_tol=1e-5)):
                return [f"inconsistent {name} sample clock"]
    return []


def check_schedule(request, result, name):
    """A missing interior sample can hide a brief reversal, obstruction or contact."""
    spec = request.get(name)
    if not isinstance(spec, dict):
        return [f"missing {name} request"]
    at, nodes = spec.get("at"), spec.get("nodes")
    fps = result["physics_fps"]
    if (not isinstance(at, list) or not 1 <= len(at) <= 8 or not isinstance(nodes, list)
            or any(type(t) not in (int, float) or not 0 <= t <= result["frames"] / fps for t in at)):
        return [f"invalid {name} schedule"]
    # The engine rounds half ticks up and maps the duration to the last tick.
    frames = sorted(result["frames"] if t == request.get("duration") else math.floor(t * fps + 0.5) for t in at)
    rows = result.get("views_3d" if name == "view_3d" else name, [])
    if frames != [row["frame"] for row in rows]:
        return [f"{name} samples do not match the requested frames"]
    for row in rows:
        objects = row.get("objects")
        if (not isinstance(objects, list) or not all(isinstance(obj, dict) for obj in objects)
                or [obj.get("node") for obj in objects] != nodes):
            return [f"{name} samples do not match the requested nodes"]
    return []


def evaluate(record, args):
    request = None
    result = record
    if isinstance(record, dict) and "result" in record:
        if record.get("tool") != "game_run" or record.get("error") or record.get("ok") is False:
            return ["expected a successful sandbox game_run"]
        request = record.get("args")
        if not isinstance(request, dict):
            return ["missing game_run arguments"]
        result = record["result"]
        meta = record.get("logs", {})
        lines = meta.get("rah/log", []) if isinstance(meta, dict) else None
        if not isinstance(lines, list) or any(
            not isinstance(line, dict) or line.get("error") is not False
            or not isinstance(line.get("text"), str) or DIAGNOSTIC.search(line["text"]) for line in lines
        ):
            return ["invalid log or editor diagnostics during game_run"]
    problems = check_run(result, args.start, args.end)
    if problems:
        return problems
    if request is not None:
        schedules = {"movement": ("motion_3d",), "camera": ("view_3d",), "pursuit": ("motion_3d", "physics_3d")}
        for name in schedules[args.check]:
            problems = check_schedule(request, result, name)
            if problems:
                return problems
    if args.check == "movement":
        if request is None or request["motion_3d"].get("forward_axis") != "-z":
            return ["include the original game_run request with forward_axis -z for the kit courier"]
        return check_movement(result, args.model, args.player, args.start, args.end)
    if args.check == "camera":
        return check_framing(result, args.subject, args.start, args.end)
    return check_pursuit(result, args.actor, args.teammate, args.player, args.reach, args.start, args.end,
                         position=args.position, hits=args.hits, damage=args.damage)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("record", type=Path, help="saved game_run JSON with tool, args and result")
    parser.add_argument("start", type=int, help="first physics frame, inclusive")
    parser.add_argument("end", type=int, help="last physics frame, inclusive")
    checks = parser.add_subparsers(dest="check", required=True)
    movement = checks.add_parser("movement")
    movement.add_argument("model", help="path to the courier model facing local -Z")
    movement.add_argument("player", help="path to the model's AnimationPlayer")
    camera = checks.add_parser("camera")
    camera.add_argument("subject", help="path to the player mesh")
    chase = checks.add_parser("pursuit")
    chase.add_argument("actor")
    chase.add_argument("teammate")
    chase.add_argument("player")
    chase.add_argument("reach", type=float)
    chase.add_argument("--position", default="position", help="probed world position property")
    chase.add_argument("--hits", default="attacks_landed", help="probed successful hit counter")
    chase.add_argument("--damage", type=float, help="health lost per hit")
    args = parser.parse_args()
    try:
        problems = evaluate(json.loads(args.record.read_bytes()), args)
    except (OSError, ValueError, OverflowError):
        parser.error("could not read the game_run record")
    print(json.dumps({"passed": not problems, "problems": problems}))
    return int(bool(problems))


if __name__ == "__main__":
    raise SystemExit(main())
