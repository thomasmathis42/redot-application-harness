"""Check the offline movement regression against synthetic motion_3d samples."""

import copy
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests/benchmarks/beacon_yard"))
from movement import check_movement

MODEL = "Player/Model"
PLAYER = "Player/Model/AnimationPlayer"
FORWARD = [0.0, 0.0, -1.0]


def sample(frame, z, facing=FORWARD, clip="Walk", pos=0.0, length=1.0):
    elapsed, distance = {0: (0, 0), 48: (0.8, 2.375), 72: (0.4, 2), 108: (0.6, 1.725),
                         132: (0.4, 0.02), 168: (0.6, 0.025), 192: (0.4, 0.008), 270: (1.3, 0)}[frame]
    return {"status": "ok", "frame": frame, "t": frame / 60, "objects": [
        {"node": MODEL, "type": "Node3D", "status": "ok", "position": [0.0, 0.0, z], "facing": list(facing),
         "elapsed": elapsed, "distance": distance, "backward_fraction": 0.0},
        {"node": PLAYER, "type": "AnimationPlayer", "status": "ok", "playing": True,
         "animation": clip, "position": pos, "length": length, "speed": 1.0}]}


def good():
    # Idle start, turn and walk -z, reach cover at 108, settle into Idle.
    return {"motion_3d": [
        sample(0, 12.0, facing=[0.0, 0.0, 1.0], clip="Idle", length=2.0),
        sample(48, 9.625, pos=0.5167),
        sample(72, 7.625, pos=0.9167),
        sample(108, 5.9, pos=0.5167),
        sample(132, 5.9, clip="Idle", pos=0.2, length=2.0),
        sample(168, 5.9, clip="Idle", pos=0.8, length=2.0),
        sample(192, 5.9, clip="Idle", pos=1.2, length=2.0),
        sample(270, 5.9, clip="Idle", pos=0.5, length=2.0),
    ]}


def check(result, start=0, end=270):
    return check_movement(result, MODEL, PLAYER, start, end)


def test_kit_axis_and_schedule(tmp_path):
    path = tmp_path / "game.json"
    motion = dict(nodes=[MODEL, PLAYER], at=[r["t"] for r in good()["motion_3d"]])
    result = dict(exit_code=0, ended_by="duration", physics_fps=60, frames=270, warnings=[], errors=[], log=[], **good())
    record = dict(tool="game_run", args=dict(motion_3d=motion), result=result)
    checker = ROOT / "tests/benchmarks/beacon_yard/check_run.py"
    command = [sys.executable, "-B", str(checker), str(path), "0", "270", "movement", MODEL, PLAYER]

    def run(expected):
        path.write_text(json.dumps(record), encoding="utf8")
        process = subprocess.run(command, capture_output=True, timeout=15)
        assert process.returncode == expected, process.stderr
        assert json.loads(process.stdout)["passed"] == (expected == 0)

    run(1)
    motion["forward_axis"] = "+z"
    run(1)
    motion["forward_axis"] = "-z"
    run(0)
    motion["nodes"].reverse()
    run(1)
    motion["nodes"].reverse()
    motion["at"][2] += 0.5
    run(1)
    motion["at"][2] -= 0.5
    result["motion_3d"][2]["frame"] += 1
    run(1)


def test_good():
    # Includes the turn at 0..48, a wrapped Walk loop and wrapped Idle loops.
    assert check(good()) == []


def test_reversed_facing_on_straight_walk():
    run = good()
    for row in run["motion_3d"]:
        row["objects"][0]["facing"] = [0.0, 0.0, 1.0]
    problems = check(run)
    assert "frames 48..72: facing reversed against travel (dot -1.00)" in problems
    assert any(p.startswith("frames 72..108: facing reversed") for p in problems)
    sideways = good()
    for row in sideways["motion_3d"][1:3]:
        row["objects"][0]["facing"] = [1.0, 0.0, 0.0]
    assert any("not aligned" in p for p in check(sideways))
    # A previous good pair must not mask a later reversal during a turn.
    jitter = good()
    jitter["motion_3d"][3]["objects"][0]["facing"] = [0.052, 0.0, 0.999]
    assert any("facing reversed" in p for p in check(jitter))


def test_walk_when_pinned():
    run = good()
    for i, pos in ((4, 0.9167), (5, 0.5167)):
        run["motion_3d"][i] = sample(run["motion_3d"][i]["frame"], 5.9, pos=pos)
    assert check(run) == ["frame 132: standing still while playing Walk instead of Idle",
                          "frame 168: standing still while playing Walk instead of Idle"]


def test_idle_while_travelling_and_frozen_clips():
    run = good()
    run["motion_3d"][1] = sample(48, 9.625, clip="Idle", length=2.0)
    run["motion_3d"][2] = sample(72, 7.625, clip="Idle", length=2.0)
    assert any("instead of Walk" in p for p in check(run))
    frozen = good()
    frozen["motion_3d"][2]["objects"][1]["position"] = 0.5167
    assert check(frozen) == ["frames 48..72: Walk did not advance with time",
                             "frames 72..108: Walk did not advance with time",
                             "no sustained straight travel with advancing Walk"]
    stuck = good()
    stuck["motion_3d"][7]["objects"][1]["position"] = 1.2
    assert check(stuck) == ["frames 192..270: Idle did not advance with time"]


def test_transitions_are_not_judged():
    run = good()
    # A turn mid-travel and a partial step into cover are skipped, not failed.
    run["motion_3d"][1]["objects"][0]["facing"] = [1.0, 0.0, 0.0]
    for row in run["motion_3d"][4:]:
        row["objects"][0]["position"][2] = 5.8
    run["motion_3d"][4]["objects"][0]["distance"] = 0.1
    assert check(run) == []
    # Forward from spawn, stopped at the wall before the next sample.
    run = good()
    run["motion_3d"][0]["objects"][0]["facing"] = FORWARD
    run["motion_3d"][3] = sample(108, 5.9, clip="Idle", pos=1.8, length=2.0)
    assert check(run) == []


def test_motion_between_samples_and_clip_evidence():
    result = good()
    result["motion_3d"][2]["objects"][0]["backward_fraction"] = 0.8
    assert any("most travel was backward" in p for p in check(result))
    for field in ("distance", "elapsed", "backward_fraction"):
        result = good()
        del result["motion_3d"][2]["objects"][0][field]
        assert check(result)
    loop = good()
    for row in loop["motion_3d"][4:]:
        row["objects"][0]["distance"] = 2.0  # came back to the same point
    assert check(loop) == ["no settled standstill with advancing Idle"]
    for value in (0, -1, float("inf")):
        result = good()
        result["motion_3d"][2]["objects"][1]["speed"] = value
        assert check(result)


def test_vacuous_windows_fail():
    assert check(good(), 132, 270) == ["no sustained straight travel with advancing Walk"]
    assert check(good(), 48, 108) == ["no settled standstill with advancing Idle"]
    assert check(good(), 0, 260) == ["missing motion_3d at the start or end"]
    assert check(good(), 48, 72) == ["expected an interior motion_3d sample"]


def test_incoherent_samples():
    for edit in (lambda r: r["objects"][0].update(position=[0.0, float("nan"), 1.0]),
                 lambda r: r["objects"][0].update(facing=[0.0, 1.0, 0.0]),
                 lambda r: r["objects"][1].update(playing=False),
                 lambda r: r["objects"][1].update(position=3.0),
                 lambda r: r.update(status="error"),
                 lambda r: r["objects"].append(copy.deepcopy(r["objects"][0]))):
        run = good()
        edit(run["motion_3d"][3])
        assert len(check(run)) == 1
    run = good()
    run["motion_3d"][3]["frame"] = 40
    assert check(run) == ["invalid or unordered motion_3d frames"]
    assert check({}) == ["no motion_3d evidence"]
    assert check_movement(good(), MODEL, MODEL, 0, 270)[0].startswith("expected distinct")
    assert check(good(), 10, 5) == ["invalid frame window"]
