"""Exercise the offline regression command without launching a player."""

import json
from pathlib import Path
import subprocess
import sys

CHECK = Path(__file__).resolve().parents[1] / "benchmarks" / "beacon_yard" / "check_run.py"
sys.path.insert(0, str(CHECK.parent))
from check_run import check_run


def clean():
    return dict(exit_code=0, ended_by="duration", physics_fps=60, frames=420, warnings=[], errors=[], log=[])


def test_run_contract():
    assert not check_run(clean(), 240, 414)
    for fields in (dict(errors=["error"]), dict(warnings=["warning"]), dict(exit_code=1),
                   dict(ended_by="until"), dict(physics_fps=0), dict(frames=413), dict(truncated=True),
                   dict(encoder_truncated=True), dict(missing_probes=["missing"]), dict(log_truncated=True),
                   dict(log=["engine banner\nWARNING: ObjectDB instances leaked at exit"]),
                   dict(log=["ERROR: 1 resources still in use at exit"]), dict(log=[None]),
                   dict(log=["USER ERROR: example"]), dict(log=["Parse Error: bad call"]),
                   dict(log=["USER SCRIPT WARNING: example"])):
        assert check_run({**clean(), **fields}, 240, 414)
    missing = clean()
    del missing["log"]
    assert check_run(missing, 240, 414)
    assert not check_run(dict(clean(), log=["game: warning light off", "0 errors"]), 240, 414)


def test_command(tmp_path):
    path = tmp_path / "run.json"
    obj = dict(node="Hero", status="in_view", bounds=[20, 10, 40, 90], camera_clip_risk=False,
               camera_inside_bounds=False, near_clipped=False, samples=6, blocked=0,
               occlusion="clear", clipped=False, blockers=[], framing="visible", bounds_fraction=0.0075)
    views = [dict(frame=f, t=f / 60, size=[800, 600], camera="Camera", objects=[obj], status="ok", camera_clip_risks=[],
                  clearance=dict(status="clear", count=0, nodes=[], truncated=False))
             for f in [240, 300, 414]]
    path.write_text(json.dumps(dict(clean(), views_3d=views)), encoding="utf8")
    command = [sys.executable, "-B", str(CHECK), str(path), "240", "414"]
    for args, expected in [(["camera", "Hero"], 0), (["camera", "Missing"], 1),
                           (["movement", "Hero", "Anim"], 1),
                           (["pursuit", "A", "B", "Hero", "2"], 1),
                           (["pursuit", "A", "B", "Hero", "2", "--position", "global_position",
                             "--hits", "attacks_made", "--damage", "10"], 1)]:
        result = subprocess.run(command + args, capture_output=True, timeout=15)
        assert result.returncode == expected, result.stderr
        assert json.loads(result.stdout)["passed"] == (expected == 0)
    scan = dict(nodes=["Hero"], at=[4, 5, 6.9], clearance=True)
    record = dict(tool="game_run", args=dict(view_3d=scan), result=dict(clean(), views_3d=views))

    def check(status):
        path.write_text(json.dumps(record), encoding="utf8")
        result = subprocess.run(command + ["camera", "Hero"], capture_output=True, timeout=15)
        assert result.returncode == status, result.stderr

    check(0)
    scan["at"].append(6)  # An omitted interior sample could hide clipping.
    check(1)
    scan["at"].pop()
    record["logs"] = {"rah/log": [{"error": True, "text": "failed to load"}]}
    check(1)
