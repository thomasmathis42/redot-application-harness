"""Headless runner protocol, plan validation and disposable project boundaries."""
import json
from pathlib import Path
import subprocess
import sys
from types import SimpleNamespace

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_run as runner  # noqa: E402


def records(*rows):
    return b"\n".join(b"record " + json.dumps(row, ensure_ascii=False).encode() for row in rows)


START = records(("physics_fps", 30), ("configured", 0))
END = records(("finished", {"frames": 30, "ended_by": "duration"}))


def test_protocol_merges_probes_and_keeps_shutdown_errors():
    probe = lambda x: ("probe", {"frame": 30, "t": 1, "values": x})
    streams = [b"RAH_OFFLINE_other [\"finished\",{}]", START,
               records(probe({"a": 1}), probe({"b": 2})), END,
               records(("diagnostic", {"warning": False, "message": "late\u2028error"}))]
    result = runner.decode(b"\r\n".join(streams), b"record ", 0, 100)
    assert result["probes"] == [{"t": 1, "frame": 30, "values": {"a": 1, "b": 2}}]
    assert result["seconds"] == 1 and result["fps"] == 100 and result["physics_fps"] == 30
    assert not result["ok"] and result["errors"][0]["message"] == "late\u2028error"


def test_incomplete_or_duplicate_exchange_is_never_a_pass():
    for stream in (b"", START, END):
        assert runner.decode(stream, b"record ", 0, 60)["error"]["code"] == "incomplete"
    for stream in ((START, START, END), (START, END, END)):
        with pytest.raises(ValueError):
            runner.decode(b"\n".join(stream), b"record ", 0, 60)
    for suffix, code in ((b"", 3), (b"ERROR: leaks on shutdown", 0)):
        assert not runner.decode(b"\n".join((START, END, suffix)), b"record ", code, 60)["ok"]


@pytest.mark.parametrize("plan", [[], {"instances": []}, {"fps": True}, {"discover": 1}, {"duration": 0}, {"duration": 601},
                                  {"timeline": [float("nan")]}, {"probes": ["a" * runner.MAX_PLAN]}])
def test_invalid_plans(plan):
    with pytest.raises(ValueError):
        runner.prepare(plan)


def test_isolated_batch_and_timeout(tmp_path, monkeypatch):
    source = tmp_path / "source"
    source.mkdir()
    (source / "project.godot").touch()
    work = tmp_path / "runs"
    work.mkdir()
    args = SimpleNamespace(project=source, redot=Path(sys.executable), work_root=work, jobs=2, timeout=1)

    def player(cmd, *, cwd, env, stdout, timeout, **kwargs):
        assert "--headless" in cmd and "--quit-after" in cmd
        assert cwd.parent.parent == work and Path(env["APPDATA"]).parent == cwd.parent
        assert env["RAH_DENY"] == "network" and "RAH_GAME_COUNT" not in env
        (cwd / "project.godot").write_text("changed")
        seconds = json.loads((cwd / ".rah_run/plan.json").read_bytes())["duration"]
        if seconds == 2:
            raise subprocess.TimeoutExpired(cmd, timeout)
        stream = records(("physics_fps", 60), ("configured", 0), ("finished", {"frames": seconds * 60}))
        stdout.write(stream.replace(b"record ", ("RAH_OFFLINE_" + env["RAH_RECORD_ID"] + " ").encode()))
        return SimpleNamespace(returncode=0)

    monkeypatch.setenv("RAH_DENY", "network")
    monkeypatch.setenv("RAH_GAME_COUNT", "3")
    monkeypatch.setattr(subprocess, "run", player)
    first, bad, last = runner.execute(args, [{"duration": t} for t in (3, 2, 1)])
    assert first["seconds"] == 3 and last["seconds"] == 1 and bad["error"]["code"] == "timeout"
    assert not any(work.iterdir()) and not (source / "project.godot").read_bytes()
    args.work_root = source
    with pytest.raises(ValueError, match="separate"):
        runner.execute(args, {})


@pytest.fixture
def persistent(tmp_path, monkeypatch):
    project, work = tmp_path / "source", tmp_path / "runs"
    project.mkdir()
    (project / "project.godot").touch()
    work.mkdir()
    args = runner.runner_parser("").parse_args(["--project", str(project), "--work-root", str(work),
                                               "--redot", sys.executable, "--timeout", "3", "--persistent"])
    mock = SimpleNamespace(args=args, launches=[], code=0, stream=b"")

    def player(cmd, *, cwd, env, stdout, timeout, **kwargs):
        assert cwd.parent.parent == work and not (cwd / "project.godot").read_bytes()
        (cwd / "project.godot").write_text("changed")
        plan = json.loads((cwd / ".rah_run/plan.json").read_bytes())
        mock.launches.append((plan, timeout, int(cmd[cmd.index("--quit-after") + 1])))
        if isinstance(plan, list):
            if mock.stream is None:
                raise subprocess.TimeoutExpired(cmd, timeout)
            stream, code = mock.stream, mock.code
        else:
            stream, code = START + b"\n" + END, 0
        stdout.write(stream.replace(b"record ", ("RAH_OFFLINE_" + env["RAH_RECORD_ID"] + " ").encode()))
        return SimpleNamespace(returncode=code)

    monkeypatch.setattr(subprocess, "run", player)
    yield mock
    assert not any(work.iterdir()) and not (project / "project.godot").read_bytes()


FIRST = b"\n".join((records(("batch", 0)), START, END))
SECOND = b"\n".join((records(("batch", 1)), START, END))
BATCH = FIRST + b"\n" + SECOND


def test_persistent_player_shares_launch_and_splits_timing(persistent, monkeypatch):
    plans = [{"duration": 1}, {"fps": 60, "duration": 2, "timeline": [{"t": 0, "action": "jump"}],
                               "probes": [{"path": "Hero:x", "at": [0]}]}]
    persistent.stream = FIRST + b"\r\n" + records(
        ("batch", 1), ("physics_fps", 30), ("focus", True),
        ("probe", {"frame": 0, "t": 0, "values": {"Hero:x": 1}}), ("game_tools", []), ("configured", 0),
        ("probe", {"frame": 60, "t": 2, "values": {"Hero:x": 2}}), ("finished", {"frames": 60, "ended_by": "duration"}))
    monkeypatch.setattr(runner.time, "perf_counter_ns", iter([0, 10, 50]).__next__)
    results = runner.execute(persistent.args, plans)
    assert persistent.launches == [([dict(plans[0], fps=60), plans[1]], 6, 304)]
    assert [row["seconds"] for row in results] == [1, 2]
    assert [row["batch_index"] for row in results] == [0, 1]
    assert all(row["ok"] and row["batch_size"] == 2 and row["timing_ns"] == {"prepare": 5, "player": 20}
               for row in results)
    assert not results[0]["probes"] and [p["values"]["Hero:x"] for p in results[1]["probes"]] == [1, 2]


def test_batch_requires_all_scheduled_probes():
    plans = [{"duration": 1}, {"duration": 1, "probes": [{"path": "x", "every": 0.5}, {"path": "y", "at": [1, 0.5]}]}]
    probe = lambda frame, values: records(("probe", {"frame": frame, "t": frame / 30, "values": values}))
    middle = probe(15, {"x": 1, "y": 2})
    stream = b"\n".join((FIRST, records(("batch", 1), ("physics_fps", 30)), probe(0, {"x": 0}),
                          records(("configured", 0)), middle, probe(30, {"x": 2, "y": 3}), END))
    assert len(runner.decode_batch(stream, b"record ", 60, plans)[1]["probes"]) == 3
    for replacement in (b"", probe(15, {"x": 1}), probe(15, {"z": 1}), probe(14, {"x": 1, "y": 2})):
        with pytest.raises(ValueError):
            runner.decode_batch(stream.replace(middle, replacement), b"record ", 60, plans)


@pytest.mark.parametrize("stream", [
    None, b"", START + b"\n" + END, FIRST, SECOND + b"\n" + FIRST, FIRST + b"\n" + FIRST,
    BATCH + b"\n" + SECOND, BATCH + b"\nrecord [", BATCH + b"\n" + records(("focus", True)),
    BATCH.replace(b'"batch", 0', b'"batch", false'), BATCH.replace(b'"finished"', b'"exiting"'),
    BATCH.replace(b'"finished"', b'"invalid"'), BATCH.replace(b'"frames": 30', b'"frames": 1'),
    BATCH.replace(b'"frames": 30', b'"frames": 30, "until_value": NaN'),
    BATCH.replace(b'"configured", 0', b'"configured", true'),
    BATCH.replace(START, START + b"\n" + records(("call", {}))),
    BATCH.replace(START, START + b"\n" + records(("diagnostic", {"warning": True}))),
    b"WARNING: startup\n" + BATCH, BATCH + b"\nERROR: shutdown", BATCH + b"\nSCRIPT ERROR: late",
    BATCH + b"\n  SHADER ERROR: shutdown",
])
def test_rejected_batch_replays_every_plan_in_fresh_players(persistent, stream):
    persistent.stream = stream
    results = runner.execute(persistent.args, [{"duration": 1}] * 2)
    assert [timeout for _, timeout, _ in persistent.launches] == [6, 3, 3]
    assert all(row["ok"] and "batch_index" not in row and "batch_size" not in row for row in results)


@pytest.mark.parametrize("reason", ["exit", "output", "missing_probe"])
def test_complete_looking_batch_can_still_fail(persistent, monkeypatch, reason):
    persistent.stream = BATCH
    plans = [{"duration": 1}, {"duration": 1}]
    if reason == "exit":
        persistent.code = 1
    elif reason == "output":
        monkeypatch.setattr(runner, "MAX_OUTPUT", len(BATCH))
    else:
        plans[1]["probes"] = [{"path": "Hero:x"}]
    results = runner.execute(persistent.args, plans)
    assert len(persistent.launches) == 3 and all("batch_index" not in row for row in results)


@pytest.mark.parametrize("other", [
    {"fps": 30}, {"discover": True}, {"until": {}}, {"view_3d": {}}, {"physics_3d": {}}, {"motion_3d": {}},
    {"timeline": [{"t": 0, "key": "A"}]}, {"timeline": [{"t": 0, "call": "jump", "args": {}}]},
])
def test_unsupported_arrays_skip_batch_launch(persistent, other):
    runner.execute(persistent.args, [{}, other])
    assert [timeout for _, timeout, _ in persistent.launches] == [3, 3]


@pytest.mark.parametrize("events", [
    [{"t": 0, "call": "jump"}], [{"t": 0, "action": "jump", "call": "jump"}], None,
    [{"tick": 60, "action": "jump"}], [{"t": 1, "key": "A"}], [{"t": 0, "tick": 0, "key": "B"}],
])
def test_preflight_rejects_whole_batch_before_launch(persistent, events):
    with pytest.raises(ValueError, match="plan-1: timeline"):
        runner.execute(persistent.args, [{}, {"duration": 1, "timeline": events}])
    assert persistent.launches == []


@pytest.mark.parametrize("probes", [
    [{"path": "Hero:x", "at": [0, 1.01]}], [{"path": "Hero:x", "every": 0.001}],
    [{"path": "Hero:x", "at": [1], "every": 0.1}], [{"path": "Hero:x"}] * 2,
    [{"path": "Hero:x", "tick": 2}], [{"path": "Hero:x", "at": [True]}],
])
def test_invalid_probe_schedule_prevents_launch(persistent, probes):
    with pytest.raises(ValueError, match="plan-1: probes"):
        runner.execute(persistent.args, [{}, {"duration": 1, "probes": probes}])
    assert persistent.launches == []


def test_tick_batch_uses_override_and_preserves_request(persistent):
    (persistent.args.project / "override.cfg").write_text("[physics]\ncommon/physics_ticks_per_second = 30 ; Hz\n")
    persistent.stream = BATCH
    event = {"tick": 15, "action": "jump"}
    plan = {"duration": 1, "timeline": [event]}
    results = runner.execute(persistent.args, [plan, plan])
    assert all(row["ok"] for row in results)
    assert len(persistent.launches) == 1
    for sent in persistent.launches[0][0]:
        assert sent["fps"] == 60 and sent["timeline"] == [{"t": 0.5, "action": "jump"}]
    assert plan["timeline"] == [{"tick": 15, "action": "jump"}]


def test_unexpected_player_rate_cannot_pass_tick_run(persistent):
    with pytest.raises(ValueError, match="player physics rate"):
        runner.execute(persistent.args, {"timeline": [{"tick": 1, "action": "go"}]})


def test_strict_request_json():
    with pytest.raises(ValueError, match="duplicate JSON field: tick"):
        runner.load_request(b'{"timeline":[{"tick":1,"tick":2}]}')
    with pytest.raises(ValueError, match="line 1, column 2.*double quotes"):
        runner.load_request(b'{duration:1}')


def test_mixed_time_order_error_keeps_structured_details(persistent):
    events = [{"tick": 20}, {"t": 0.1}, {"tick": 30}, {"tick": 29}]
    with pytest.raises(ValueError) as caught:
        runner.execute(persistent.args, [{}, {"timeline": [dict(e, key="A") for e in events]}])
    details = runner.bad_argument(caught.value)["error"]["details"]
    assert details["plan"] == 1 and details["argument"] == "timeline[1].t"
    assert details["reason"] == "unordered" and details["unordered_indices"] == [1, 3]
    assert persistent.launches == []


def test_feature_specific_rate_defers_seconds_but_never_guesses_ticks(persistent):
    (persistent.args.project / "override.cfg").write_text("[physics]\ncommon/physics_ticks_per_second.windows=120")
    runner.execute(persistent.args, {"duration": 1, "timeline": [{"t": 0.993, "action": "jump"}]})
    with pytest.raises(ValueError, match="feature overrides"):
        runner.execute(persistent.args, {"timeline": [{"tick": 2, "action": "jump"}]})
    assert len(persistent.launches) == 1


def test_persistence_requires_opt_in_and_multiple_plans(persistent):
    runner.execute(persistent.args, {})
    runner.execute(persistent.args, [{}])
    persistent.args.persistent = False
    runner.execute(persistent.args, [{}, {}])
    assert [timeout for _, timeout, _ in persistent.launches] == [3] * 4


def test_batch_limit_includes_array_delimiters(persistent, monkeypatch):
    plans = [{"duration": 1}] * 32
    persistent.stream = b"\n".join(b"\n".join((records(("batch", i)), START, END)) for i in range(32))
    results = runner.execute(persistent.args, plans)
    assert len(persistent.launches) == 1 and results[-1]["batch_size"] == 32
    monkeypatch.setattr(runner, "MAX_PLAN", len(runner.prepare(plans[0])[0]))
    results = runner.execute(persistent.args, plans)
    assert len(persistent.launches) == 33 and all("batch_size" not in result for result in results)
