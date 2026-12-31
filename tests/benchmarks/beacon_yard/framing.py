"""Check recorded game_run view_3d samples for a subject kept in frame.

Offline and standard library only. Feed it the structuredContent of a
finished game_run whose view_3d request named the subject mesh and enabled clearance.
"""

import math

# Flag extreme close-ups even if back-face culling hides the subject.
FULL_SCREEN = 0.9
# Also flag a subject whose bounds cover this share of the viewport area.
OVERSIZED = 0.5
# More than this share of the occlusion samples hidden counts as blocked.
BLOCKED = 0.5
# view_3d casts a 3 by 3 grid of occlusion rays.
RAYS = 9


def _frame(row):
    frame = row.get("frame") if isinstance(row, dict) else None
    return frame if type(frame) is int and frame >= 0 else None


def _numbers(value, count):
    return (isinstance(value, list) and len(value) == count
            and all(type(n) in (int, float) and math.isfinite(n) for n in value))


def _paths(value):
    return isinstance(value, list) and all(isinstance(path, str) and path for path in value)


def _clearance(row):
    """Return every near-plane cut, or None for missing or incomplete evidence."""
    scan = row.get("clearance")
    if not isinstance(scan, dict) or not _paths(scan.get("nodes")) or scan.get("truncated") is not False:
        return None
    nodes, count = scan["nodes"], scan.get("count")
    if type(count) is not int or count != len(nodes):
        return None
    if scan.get("status") != ("intersecting" if count else "clear"):
        return None
    return nodes


def _subject(row, subject):
    """Problems with one in-window sample; unrelated meshes are ignored."""
    if row.get("status") != "ok":
        return [f"view status is {row.get('status')!r}"]
    if not isinstance(row.get("camera"), str) or not row["camera"]:
        return ["no camera"]
    size = row.get("size")
    if not _numbers(size, 2) or min(size) <= 0:
        return ["invalid viewport size"]
    cut = _clearance(row)
    if cut is None:
        return ["invalid clearance"]
    risks = row.get("camera_clip_risks")
    if not _paths(risks):
        return ["invalid camera_clip_risks"]
    objects = row.get("objects")
    found = [o for o in objects if isinstance(o, dict) and o.get("node") == subject] if isinstance(objects, list) else []
    if len(found) != 1:
        return [f"subject listed {len(found)} times"]
    mesh = found[0]
    if mesh.get("status") != "in_view":
        return [f"subject is {mesh.get('status')!r}"]
    bounds, samples, blocked = mesh.get("bounds"), mesh.get("samples"), mesh.get("blocked")
    if not _numbers(bounds, 4) or bounds[2] <= 0 or bounds[3] <= 0:
        return ["invalid subject bounds"]
    if (min(bounds[:2]) < 0 or bounds[0] + bounds[2] > size[0] + 0.01
            or bounds[1] + bounds[3] > size[1] + 0.01):
        return ["subject bounds outside viewport"]
    if type(samples) is not int or type(blocked) is not int or not 0 < samples <= RAYS or not 0 <= blocked <= samples:
        return ["invalid occlusion samples"]
    flags = [mesh.get(name) for name in ("near_clipped", "camera_inside_bounds", "camera_clip_risk", "clipped")]
    if any(type(flag) is not bool for flag in flags):
        return ["invalid clipping flags"]
    near, inside, risk, clipped = flags
    occlusion, blockers = mesh.get("occlusion"), mesh.get("blockers")
    if occlusion not in ("clear", "partial", "blocked"):
        return ["missing or unknown occlusion"]
    if "framing" in mesh and mesh["framing"] not in ("visible", "partial", "blocked", "inside_bounds", "near_cut"):
        return ["unknown framing"]
    wide = bounds[2] >= size[0] * FULL_SCREEN
    tall = bounds[3] >= size[1] * FULL_SCREEN
    area = bounds[2] * bounds[3] / (size[0] * size[1])
    # The report must agree with itself before any of it is trusted.
    if not _paths(blockers) or subject in blockers:
        return ["invalid blockers"]
    expected = "clear" if not blocked else "blocked" if blocked == samples else "partial"
    if occlusion != expected or bool(blockers) != bool(blocked):
        return ["occlusion contradicts the blocked samples"]
    if risk != (near or (inside and wide and tall)) or (subject in risks) != risk:
        return ["camera clip risk contradicts the clipping flags"]
    if "framing" not in mesh or "bounds_fraction" not in mesh:
        return ["framing fields do not match the clearance scan"]
    fraction = mesh["bounds_fraction"]
    if type(fraction) not in (int, float) or not 0 <= fraction <= 1 or abs(fraction - area) > 0.001:
        return ["bounds_fraction contradicts the bounds"]
    framing = "visible" if occlusion == "clear" else occlusion
    if near or inside:
        framing = "near_cut" if near else "inside_bounds"
    if mesh["framing"] != framing:
        return ["framing contradicts the clipping and occlusion fields"]
    if near != (subject in cut):
        return ["clearance contradicts the near plane flag"]
    problems = []
    if near:
        problems.append("subject cut by the near plane")
    if inside:
        problems.append("camera inside the subject bounds")
    if risk:
        problems.append("subject is a camera clip risk")
    if wide or tall or area >= OVERSIZED:
        problems.append("subject bounds fill the screen")
    elif clipped:
        problems.append("subject cut off at the view edge")
    if blocked > samples * BLOCKED:
        problems.append(f"subject blocked on {blocked} of {samples} samples")
    walls = [node for node in cut if node != subject]
    if walls:
        problems.append("camera cuts into " + ", ".join(walls))
    return problems


def check_framing(result: dict, subject: str, release_frame: int, end_frame: int) -> list[str]:
    """Return what is wrong with the subject's framing from release to end.

    An empty list means samples sit on both frames with at least one between,
    and every one of them is self-consistent and shows the whole subject in
    view at a readable size, not blocked, with the camera clear of it and of
    any mesh a clearance scan found.
    """
    if not isinstance(subject, str) or not subject:
        return ["subject must be a node path"]
    if type(release_frame) is not int or type(end_frame) is not int or not 0 <= release_frame < end_frame:
        return ["release_frame must be before end_frame"]
    rows = result.get("views_3d") if isinstance(result, dict) else None
    if not isinstance(rows, list) or not rows:
        return ["no views_3d samples"]
    frames = [_frame(row) for row in rows]
    if None in frames:
        return ["a views_3d sample has no valid frame"]
    if any(later <= earlier for earlier, later in zip(frames, frames[1:])):
        return ["views_3d samples are out of order"]
    problems = []
    if release_frame not in frames:
        problems.append(f"no sample at release frame {release_frame}")
    if end_frame not in frames:
        problems.append(f"no sample at end frame {end_frame}")
    if not any(release_frame < frame < end_frame for frame in frames):
        problems.append("no sample between release and end")
    for frame, row in zip(frames, rows):
        if release_frame <= frame <= end_frame:
            problems += [f"frame {frame}: {problem}" for problem in _subject(row, subject)]
    return problems
