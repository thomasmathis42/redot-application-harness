"""Check real travel, facing and clip progression on a straight walk into cover."""

import math

TRAVEL = 0.5        # metres between samples that count as sustained travel
STILL = 0.02        # metres between samples that count as standing still
FACING_SAME = 0.999  # facing dot between ends for a travel pair to be straight
ALIGNED = 0.7       # minimum facing dot with the travel direction
CLIP_SLACK = 0.1    # seconds of allowed clip-position drift
WALK, IDLE = "Walk", "Idle"


def _number(value):
    return type(value) in (int, float) and math.isfinite(value)


def _vector(value):
    if not isinstance(value, list) or len(value) != 3 or not all(map(_number, value)):
        raise ValueError("invalid vector")
    return value


def _object(row, node):
    objects = row.get("objects")
    if not isinstance(objects, list) or not all(isinstance(o, dict) for o in objects):
        raise ValueError(f"invalid objects at frame {row['frame']}")
    found = [o for o in objects if o.get("node") == node]
    if len(found) != 1 or found[0].get("status") != "ok":
        raise ValueError(f"missing or ambiguous {node} at frame {row.get('frame')}")
    return found[0]


def _sample(row, model, player):
    if row.get("status") != "ok" or not _number(row.get("t")):
        raise ValueError(f"motion_3d failed at frame {row.get('frame')}")
    body, anim = _object(row, model), _object(row, player)
    x, _, z = _vector(body.get("position"))
    fx, _, fz = _vector(body.get("facing"))
    norm = math.hypot(fx, fz)
    if norm < 0.5:
        raise ValueError(f"no horizontal facing at frame {row['frame']}")
    clip = (anim.get("animation"), anim.get("position"), anim.get("length"), anim.get("speed"))
    if (anim.get("type") != "AnimationPlayer" or anim.get("playing") is not True or clip[0] not in (WALK, IDLE)
            or not all(map(_number, clip[1:])) or clip[2] <= 0 or clip[3] <= 0 or not 0 <= clip[1] <= clip[2] + 1e-6):
        raise ValueError(f"invalid animation state at frame {row['frame']}")
    return {"t": row["t"], "point": (x, z), "facing": (fx / norm, fz / norm), "clip": clip, "body": body}


def _advances(a, b, dt):
    _, pa, length, speed = a["clip"]
    if b["clip"][2:] != (length, speed):
        return False
    gap = ((b["clip"][1] - pa) - dt * speed) % length
    return min(gap, length - gap) <= CLIP_SLACK


def check_movement(result, model, player, start_frame, end_frame):
    """Require sustained walking and standing evidence in the same window."""
    if not isinstance(result, dict):
        return ["expected a game_run record"]
    if not all(isinstance(n, str) and n for n in (model, player)) or model == player:
        return ["expected distinct model and animation player nodes"]
    if type(start_frame) is not int or type(end_frame) is not int or not 0 <= start_frame < end_frame:
        return ["invalid frame window"]
    rows = result.get("motion_3d")
    if not isinstance(rows, list) or not rows:
        return ["no motion_3d evidence"]
    window, last = [], -1
    try:
        for row in rows:
            frame = row.get("frame") if isinstance(row, dict) else None
            if type(frame) is not int or frame <= last:
                return ["invalid or unordered motion_3d frames"]
            last = frame
            if start_frame <= frame <= end_frame:
                window.append((frame, _sample(row, model, player)))
    except (ValueError, OverflowError) as error:
        return [str(error)]
    frames = [f for f, _ in window]
    if start_frame not in frames or end_frame not in frames:
        return ["missing motion_3d at the start or end"]
    if len(window) < 3:
        return ["expected an interior motion_3d sample"]

    problems, travelled, settled = [], False, False
    for (fa, a), (fb, b) in zip(window, window[1:]):
        dt = b["t"] - a["t"]
        dx, dz = b["point"][0] - a["point"][0], b["point"][1] - a["point"][1]
        step = math.hypot(dx, dz)
        span = f"frames {fa}..{fb}"
        distance, elapsed = b["body"].get("distance"), b["body"].get("elapsed")
        if (not _number(elapsed) or not _number(distance) or dt <= 0 or abs(elapsed - dt) > 1e-4
                or distance < 0 or distance + 1e-4 < step):
            return [f"{span}: missing or inconsistent continuous motion"]
        same = a["facing"][0] * b["facing"][0] + a["facing"][1] * b["facing"][1]
        if step >= TRAVEL and step >= 0.9 * distance:
            dot = (b["facing"][0] * dx + b["facing"][1] * dz) / step
            backward = b["body"].get("backward_fraction")
            if not _number(backward) or not 0 <= backward <= 1:
                return [f"{span}: missing or invalid backward fraction"]
            if dot < -ALIGNED:
                problems.append(f"{span}: facing reversed against travel (dot {dot:.2f})")
            elif backward > 0.5:
                problems.append(f"{span}: most travel was backward between samples")
            elif same >= FACING_SAME and dot < ALIGNED:
                problems.append(f"{span}: facing not aligned with travel (dot {dot:.2f})")
            # A span crossing the start or stop can have a different clip at each end.
            if same < FACING_SAME or a["clip"][0] != b["clip"][0]:
                continue
            if b["clip"][0] != WALK:
                problems.append(f"{span}: travelled while playing {IDLE} instead of {WALK}")
            elif not _advances(a, b, dt):
                problems.append(f"{span}: {WALK} did not advance with time")
            else:
                travelled |= abs(a["clip"][1] - b["clip"][1]) > 1e-5
        elif step < STILL and distance < 0.05:
            if b["clip"][0] != IDLE:
                problems.append(f"frame {fb}: standing still while playing {b['clip'][0]} instead of {IDLE}")
            elif a["clip"][0] == IDLE:
                if not _advances(a, b, dt):
                    problems.append(f"{span}: {IDLE} did not advance with time")
                else:
                    settled |= abs(a["clip"][1] - b["clip"][1]) > 1e-5
    if not travelled:
        problems.append("no sustained straight travel with advancing Walk")
    if not settled:
        problems.append("no settled standstill with advancing Idle")
    return problems
