"""Check the offline framing regression against synthetic view samples."""

import copy
from pathlib import Path
import sys

import pytest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests/benchmarks/beacon_yard"))
from framing import check_framing

SUBJECT = "Hero/Mesh"
WALL = "Level/Wall"


def mesh(node=SUBJECT, **changes):
    row = {
        "node": node, "status": "in_view", "bounds": [610.0, 332.0, 67.0, 138.0], "clipped": False,
        "near_clipped": False, "camera_inside_bounds": False, "camera_clip_risk": False,
        "samples": 7, "blocked": 0, "blockers": [], "occlusion": "clear",
        "bounds_fraction": 0.01, "framing": "visible",
    }
    row.update(changes)
    return row


def view(frame, *objects, **changes):
    row = {
        "frame": frame, "t": frame / 60, "status": "ok", "camera": "Rig/Camera", "size": [1280.0, 720.0],
        "camera_clip_risks": [], "picks": [], "objects": list(objects or [mesh()]),
        "clearance": {"status": "clear", "nodes": [], "count": 0, "truncated": False},
    }
    row.update(changes)
    return row


def cut(*nodes, **changes):
    scan = {"status": "intersecting" if nodes else "clear", "nodes": list(nodes), "count": len(nodes), "truncated": False}
    scan.update(changes)
    return scan


def run(*views):
    return {"views_3d": list(views or [view(60), view(100), view(130), view(200)])}


def check(result):
    return check_framing(result, SUBJECT, 100, 200)


def test_good():
    assert check(run()) == []
    # Earlier trouble and unrelated geometry are not the subject after release.
    wall = mesh(WALL, bounds=[0.0, 0.0, 1280.0, 720.0], clipped=True, blocked=7, occlusion="blocked",
                framing="blocked", bounds_fraction=1.0)
    before = view(60, mesh(camera_inside_bounds=True, framing="inside_bounds"), clearance=cut(WALL))
    later = [view(frame, mesh(), wall) for frame in (100, 130, 200)]
    assert check(run(before, *later, view(260, mesh(status="behind")))) == []
    # One hidden sample of seven is still a readable subject, whether or not the wall was requested.
    graze = mesh(blocked=1, blockers=[WALL], occlusion="partial", framing="partial")
    assert check(run(view(100), view(150, graze), view(200, graze, mesh(WALL)))) == []
    # A close subject below the size limits that stays whole in the view.
    close = mesh(bounds=[400.0, 100.0, 480.0, 600.0], bounds_fraction=480 * 600 / (1280 * 720), samples=9)
    assert check(run(view(100), view(150, close), view(200))) == []


@pytest.mark.parametrize("result, expected", [
    ({}, "no views_3d samples"),
    ({"views_3d": []}, "no views_3d samples"),
    (None, "no views_3d samples"),
    (run(view(100), view(200)), "no sample between release and end"),
    (run(view(60), view(130), view(200)), "no sample at release frame 100"),
    (run(view(100), view(130), view(190)), "no sample at end frame 200"),
    (run(view(100), view(150), view(130), view(200)), "views_3d samples are out of order"),
    (run(view(100), view(130), view(130), view(200)), "views_3d samples are out of order"),
    (run(view(100), view(True), view(200)), "a views_3d sample has no valid frame"),
    (run(view(100), "row", view(200)), "a views_3d sample has no valid frame"),
])
def test_coverage(result, expected):
    assert check(result) == [expected]


@pytest.mark.parametrize("bad, expected", [
    (view(130, status="no_camera"), "view status is 'no_camera'"),
    (view(130, camera=None), "no camera"),
    (view(130, size=[1280.0, 0.0]), "invalid viewport size"),
    (view(130, mesh(WALL)), "subject listed 0 times"),
    (view(130, mesh(), mesh()), "subject listed 2 times"),
    (view(130, objects=None), "subject listed 0 times"),
    (view(130, {"node": SUBJECT, "status": "missing"}), "subject is 'missing'"),
    (view(130, {"node": SUBJECT, "status": "outside"}), "subject is 'outside'"),
    (view(130, mesh(bounds=[0.0, 0.0, float("nan"), 10.0])), "invalid subject bounds"),
    (view(130, mesh(bounds=[0.0, 0.0, 10.0])), "invalid subject bounds"),
    (view(130, mesh(bounds=[10, 40, 30, 660], bounds_fraction=30 * 660 / (1280 * 720))), "subject bounds fill the screen"),
    (view(130, mesh(bounds=[200, 100, 900, 520], bounds_fraction=900 * 520 / (1280 * 720))), "subject bounds fill the screen"),
    (view(130, mesh(bounds=[450.0, 217.0, 298.0, 503.0], bounds_fraction=0.1627, clipped=True)),
     "subject cut off at the view edge"),
    (view(130, mesh(bounds=[1280, 10, 20, 40])), "subject bounds outside viewport"),
    (view(130, mesh(occlusion="unknown")), "missing or unknown occlusion"),
    (view(130, mesh(framing="invalid")), "unknown framing"),
    (view(130, mesh(samples=0)), "invalid occlusion samples"),
    (view(130, mesh(blocked=8)), "invalid occlusion samples"),
    (view(130, mesh(near_clipped=None)), "invalid clipping flags"),
    (view(130, mesh(samples=10)), "invalid occlusion samples"),
    (view(130, mesh(clipped=None)), "invalid clipping flags"),
    (view(130, mesh(blocked=7, blockers=[WALL], occlusion="blocked", framing="blocked")), "subject blocked on 7 of 7 samples"),
    (view(130, mesh(blocked=4, blockers=[WALL], occlusion="partial", framing="partial")), "subject blocked on 4 of 7 samples"),
    (view(130, mesh(bounds=[0.0, 0.0, 1280.0, 720.0], bounds_fraction=1.0)), "subject bounds fill the screen"),
    # A wall the request never named still shows up in the clearance scan.
    (view(130, clearance=cut(WALL, "Level/Cover")), "camera cuts into Level/Wall, Level/Cover"),
    (view(130, mesh(), mesh(WALL), clearance=cut(WALL)), "camera cuts into Level/Wall"),
])
def test_bad_sample(bad, expected):
    assert check(run(view(100), bad, view(200))) == [f"frame 130: {expected}"]


@pytest.mark.parametrize("bad, expected", [
    (view(130, clearance=None), "invalid clearance"),
    (view(130, clearance={"status": "clear"}), "invalid clearance"),
    (view(130, clearance=cut(status="intersecting")), "invalid clearance"),
    (view(130, clearance=cut(WALL, status="clear")), "invalid clearance"),
    (view(130, clearance=cut(WALL, count=0)), "invalid clearance"),
    (view(130, clearance=cut(WALL, count=2)), "invalid clearance"),
    (view(130, clearance=cut(WALL, truncated=None)), "invalid clearance"),
    (view(130, clearance=cut(status="intersecting", count=1, truncated=True)), "invalid clearance"),
    (view(130, clearance=cut(7)), "invalid clearance"),
    (view(130, camera_clip_risks=None), "invalid camera_clip_risks"),
    (view(130, mesh(blockers=None)), "invalid blockers"),
    (view(130, mesh(blocked=1, blockers=[SUBJECT], occlusion="partial", framing="partial")), "invalid blockers"),
    (view(130, mesh(blocked=7)), "occlusion contradicts the blocked samples"),
    (view(130, mesh(blocked=1, occlusion="partial", framing="partial")), "occlusion contradicts the blocked samples"),
    (view(130, mesh(blockers=[WALL])), "occlusion contradicts the blocked samples"),
    (view(130, mesh(blocked=7, blockers=[WALL], occlusion="partial", framing="partial")),
     "occlusion contradicts the blocked samples"),
    (view(130, mesh(blocked=3, blockers=[WALL], occlusion="blocked", framing="blocked")),
     "occlusion contradicts the blocked samples"),
    (view(130, mesh(camera_clip_risk=True), camera_clip_risks=[SUBJECT]), "camera clip risk contradicts the clipping flags"),
    (view(130, camera_clip_risks=[SUBJECT]), "camera clip risk contradicts the clipping flags"),
    (view(130, mesh(near_clipped=True, framing="near_cut"), clearance=cut(SUBJECT)),
     "camera clip risk contradicts the clipping flags"),
    (view(130, {key: value for key, value in mesh().items() if key != "framing"}),
     "framing fields do not match the clearance scan"),
    (view(130, {key: value for key, value in mesh().items() if key != "bounds_fraction"}),
     "framing fields do not match the clearance scan"),
    (view(130, mesh(bounds_fraction=0.5)), "bounds_fraction contradicts the bounds"),
    (view(130, mesh(bounds_fraction=None)), "bounds_fraction contradicts the bounds"),
    (view(130, mesh(framing="blocked")), "framing contradicts the clipping and occlusion fields"),
    (view(130, mesh(camera_inside_bounds=True)), "framing contradicts the clipping and occlusion fields"),
    (view(130, clearance=cut(SUBJECT)), "clearance contradicts the near plane flag"),
    (view(130, mesh(near_clipped=True, camera_clip_risk=True, framing="near_cut"), camera_clip_risks=[SUBJECT]),
     "clearance contradicts the near plane flag"),
])
def test_contradiction(bad, expected):
    assert check(run(view(100), bad, view(200))) == [f"frame 130: {expected}"]


def test_no_clearance_scan():
    row = view(130)
    del row["clearance"]
    assert check(run(view(100), row, view(200))) == ["frame 130: invalid clearance"]
    # An ordinary view without a scan also omits these two fields.
    del row["objects"][0]["framing"], row["objects"][0]["bounds_fraction"]
    assert check(run(view(100), row, view(200))) == ["frame 130: invalid clearance"]


def test_camera_in_subject():
    inside = mesh(bounds=[0.0, 0.0, 1280.0, 720.0], clipped=True, camera_inside_bounds=True,
                  camera_clip_risk=True, bounds_fraction=1.0, framing="inside_bounds")
    problems = check(run(view(100), view(130, inside, camera_clip_risks=[SUBJECT]), view(200)))
    assert problems == [f"frame 130: {text}" for text in (
        "camera inside the subject bounds", "subject is a camera clip risk", "subject bounds fill the screen")]
    near = mesh(near_clipped=True, camera_clip_risk=True, framing="near_cut")
    problems = check(run(view(100), view(130, near, camera_clip_risks=[SUBJECT], clearance=cut(SUBJECT, WALL)), view(200)))
    assert problems == ["frame 130: subject cut by the near plane", "frame 130: subject is a camera clip risk",
                        "frame 130: camera cuts into Level/Wall"]
    # A truncated scan may leave the subject off its list.
    cuts = [f"Level/Rod{number}" for number in range(16)]
    capped = view(130, near, camera_clip_risks=[SUBJECT], clearance=cut(*cuts, count=18, truncated=True))
    assert check(run(view(100), capped, view(200))) == ["frame 130: invalid clearance"]
    # Every sample in the window is reported, including both ends.
    rows = [view(frame, inside, camera_clip_risks=[SUBJECT]) for frame in (100, 130, 200)]
    assert len(check(run(*rows))) == 9


def test_arguments_and_input_untouched():
    result = run()
    kept = copy.deepcopy(result)
    assert check_framing(result, "", 100, 200) == ["subject must be a node path"]
    assert check_framing(result, SUBJECT, 200, 100) == ["release_frame must be before end_frame"]
    assert check_framing(result, SUBJECT, 100, 100) == ["release_frame must be before end_frame"]
    assert check_framing(result, SUBJECT, True, 200) == ["release_frame must be before end_frame"]
    assert check(result) == [] and result == kept
