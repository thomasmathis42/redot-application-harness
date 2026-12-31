"""Evaluate a two-sentry approach to a stationary player in a game_run record."""

import math

STATIONARY = 0.3  # maximum horizontal drift from the initial player position
AGREEMENT = 0.15  # maximum gap between a probed and a recorded position


def _number(value):
    return type(value) in (int, float) and math.isfinite(value)


def _samples(result, name, start, end):
    rows = result.get(name)
    if not isinstance(rows, list) or not rows:
        raise ValueError(f"no {name} evidence")
    window = {}
    last = -1
    for row in rows:
        frame = row.get("frame") if isinstance(row, dict) else None
        if type(frame) is not int or frame <= last:
            raise ValueError(f"invalid or unordered {name} frames")
        if start <= frame <= end:
            if name != "probes" and row.get("status") != "ok":
                raise ValueError(f"{name} failed at frame {frame}")
            window[frame] = row
        last = frame
    if start not in window or end not in window:
        raise ValueError(f"missing {name} at the start or end")
    return window


def _object(row, node):
    objects = row.get("objects")
    if not isinstance(objects, list) or not all(isinstance(obj, dict) for obj in objects):
        raise ValueError(f"invalid objects at frame {row['frame']}")
    found = [obj for obj in objects if obj.get("node") == node]
    if len(found) != 1 or found[0].get("status") != "ok":
        raise ValueError(f"missing or ambiguous {node} at frame {row['frame']}")
    return found[0]


def _point(value):
    if isinstance(value, dict):
        text = value.get("text", "")
        if isinstance(text, str) and text.startswith("Vector3(") and text.endswith(")"):
            value = [float(n) for n in text[8:-1].split(",")]
    if not isinstance(value, list) or len(value) != 3 or not all(map(_number, value)):
        raise ValueError("invalid position")
    return value[0], value[2]


def check_pursuit(result, actor, teammate, player, reach, start_frame, end_frame,
                  *, position="position", hits="attacks_landed", damage=None):
    """Return failures for a crowd approach. A stationary attack in reach is allowed.

    position and hits name the probed properties. With damage set, every probe
    sample must show the player health lost to exactly that much per counted hit.
    """
    bodies = (actor, teammate)
    if not isinstance(result, dict) or not _number(reach) or reach <= 0:
        return ["expected a game_run record and a positive reach"]
    if not all(isinstance(n, str) and n for n in (*bodies, player)) or len({*bodies, player}) != 3:
        return ["expected three distinct nodes"]
    if type(start_frame) is not int or type(end_frame) is not int or not 0 <= start_frame < end_frame:
        return ["invalid frame window"]
    if not all(isinstance(n, str) and n for n in (position, hits)):
        return ["expected position and hit property names"]
    if damage is not None and (not _number(damage) or damage <= 0):
        return ["expected a positive damage per hit"]

    positions, values, problems = {}, {}, []
    contacts = {body: [] for body in bodies}
    try:
        motion, physics, probes = (_samples(result, name, start_frame, end_frame)
                                   for name in ("motion_3d", "physics_3d", "probes"))
        if motion.keys() != physics.keys() or len(motion) < 3:
            return ["expected matching motion and contact samples including an interior frame"]
        origin = before = None
        out_of_reach = set()
        health_key = f"{player}:health"
        health_problem = None
        for frame, row in probes.items():
            v = row.get("values")
            if not isinstance(v, dict) or not _number(v.get(health_key)) or v[health_key] < 0:
                return [f"invalid health probe at frame {frame}"]
            values[frame] = v
            point = _point(v.get(f"{player}:{position}"))
            if origin is None:
                origin = point
            if math.dist(point, origin) > STATIONARY:
                return [f"{player} moved at frame {frame}"]
            for body in bodies:
                count = v.get(f"{body}:{hits}")
                if v.get(f"{body}:alive") is not True or type(count) is not int or count < 0:
                    return [f"expected a live {body} with an attack count at frame {frame}"]
                gap = math.dist(_point(v.get(f"{body}:{position}")), point)
                if before is None:
                    continue
                if count < before[f"{body}:{hits}"]:
                    return [f"{body} {hits} decreased at frame {frame}"]
                if count == before[f"{body}:{hits}"]:
                    continue
                if before[health_key] == 0:
                    return [f"{body} {hits} increased after defeat at frame {frame}"]
                if gap > reach + AGREEMENT and body not in out_of_reach:
                    out_of_reach.add(body)
                    problems.append(f"{body} {hits} increased outside reach at {gap:.2f} at frame {frame}")
            if not health_problem and before is not None and v[health_key] > before[health_key]:
                health_problem = f"{player} health rose at frame {frame}"
            if not health_problem and damage is not None:
                first = values[start_frame]
                counted = sum(v[f"{body}:{hits}"] - first[f"{body}:{hits}"] for body in bodies)
                expected = max(first[health_key] - damage * counted, 0)
                if not math.isclose(v[health_key], expected, abs_tol=1e-6):
                    health_problem = (f"{player} health {v[health_key]:g} at frame {frame} does not match "
                                      f"{counted} counted hits of {damage:g}, expected {expected:g}")
            before = v
        for frame, row in motion.items():
            if frame not in values:
                return [f"missing probes at frame {frame}"]
            for node in (*bodies, player):
                point = _point(_object(row, node).get("position"))
                if math.dist(point, _point(values[frame].get(f"{node}:{position}"))) > AGREEMENT:
                    return [f"{node} probe and motion disagree at frame {frame}"]
                positions[frame, node] = point
            for body in bodies:
                agent = _object(row, f"{body}/Agent")
                if frame == start_frame and agent.get("navigation_status") != "following":
                    return [f"{body} was not following a route at the start"]
                obj = _object(physics[frame], body)
                if math.dist(_point(obj.get("position")), positions[frame, body]) > AGREEMENT:
                    return [f"{body} physics and motion disagree at frame {frame}"]
                touches = obj.get("contacts")
                if (obj.get("contact_status") != "ok" or obj.get("truncated") is not False or not isinstance(touches, list)
                        or type(obj.get("contact_count")) is not int or obj["contact_count"] != len(touches)
                        or any(not isinstance(touch, dict) or not isinstance(touch.get("collider"), str) for touch in touches)):
                    return [f"incomplete {body} contacts at frame {frame}"]
                contacts[body].append({touch["collider"] for touch in touches})
    except (ValueError, OverflowError) as error:
        return [str(error)]

    start, end = values[start_frame], values[end_frame]
    if health_problem:
        problems.append(health_problem)
    if end[health_key] >= start[health_key]:
        problems.append(f"{player} health did not drop")
    for body, other in ((actor, teammate), (teammate, actor)):
        if math.dist(positions[start_frame, body], positions[start_frame, player]) <= reach:
            problems.append(f"{body} started within reach")
        if end[f"{body}:{hits}"] <= start[f"{body}:{hits}"]:
            problems.append(f"{body} {hits} did not increase")
        distance = math.dist(positions[end_frame, body], positions[end_frame, player])
        if distance > reach:
            if all(other in sample for sample in contacts[body][-2:]):
                problems.append(f"{body} arrested outside reach at {distance:.2f} with repeated {other} contact")
            else:
                problems.append(f"{body} did not reach {player} by frame {end_frame}")
    return problems
