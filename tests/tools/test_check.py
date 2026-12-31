"""End-to-end report contract, with a recorded player in place of the engine."""
import json
from pathlib import Path
import sys
from types import SimpleNamespace

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_check  # noqa: E402


def options(tmp_path, **overrides):
    return SimpleNamespace(**dict({"project": tmp_path / "game", "reference": None, "limit": 8,
                                   "plans": None, "plans_only": False, "tolerance": 1e-5,
                                   "adaptive": False, "retest": None, "case": None}, **overrides))


def run(x=0, y=0):
    return {"ok": True, "exit_code": 0, "fps": 60, "physics_fps": 60, "frames": 120,
            "ended_by": "duration", "errors": [], "warnings": [], "calls": [],
            "probes": [{"frame": 12, "t": 0.2, "values": {"Hero:position:x": 0, "Hero:position:y": 0}},
                       {"frame": 24, "t": 0.4, "values": {"Hero:position:x": x, "Hero:position:y": y}}]}


def catalog():
    return {"actions": ["east", "north"], "paths": ["Hero:position:x", "Hero:position:y"],
            "scripts": {"Hero": "res://hero.gd"}, "truncated": False}


def test_reference_discovers_once_and_replays_identical_plans(tmp_path, monkeypatch):
    args = options(tmp_path, reference=tmp_path / "good")
    requests = []

    def execute(target, request):
        requests.append((target.project, request))
        if isinstance(request, dict):
            return dict(run(), catalog=catalog())
        return [run(int(target.project == args.project)) for plan in request]

    monkeypatch.setattr(rah_check.rah_run, "execute", execute)
    report = rah_check.check(args)
    assert [p for p, _ in requests] == [args.reference, args.reference, args.project]
    assert requests[0][1]["discover"] is True and requests[1][1] == requests[2][1]
    assert report["compared"] and not report["ok"] and report["error_cases"] == len(requests[2][1])
    assert report["difference_cases"] == report["error_cases"]
    case = report["cases"][0]
    assert case["replay"] == requests[2][1][0]
    issue, = case["findings"]
    assert (issue["kind"], issue["frame"], issue["script"]) == ("probe_divergence", 24, "res://hero.gd")
    assert (issue["expected"], issue["actual"]) == (0, 1)
    assert "frame 24" in report["diagnosis"]["brief"]
    assert "Hero:position:x expected 0, actual 1" in report["diagnosis"]["brief"]


def test_brief_cli_uses_same_evidence_and_exit_status(tmp_path, monkeypatch, capsys):
    plans = tmp_path / "rules.json"
    plans.write_text(json.dumps([{
        "timeline": [{"t": t, "action": a} for t, a in [(0.2, "go"), (0.4, "next")]],
        "expect": [{"at": 0.4, "path": "Hero:position:x", "op": "eq", "value": 1}],
    }]), encoding="utf8")
    argv = ["check", "--project", "game", "--work-root", "scratch", "--plans", str(plans), "--verify"]
    monkeypatch.setattr(sys, "argv", argv)
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: [run(2)])
    assert rah_check.main() == 1
    report = json.loads(capsys.readouterr().out)
    cause, = report["diagnosis"]["causes"]
    assert cause["groups"] == [report["groups"][0]["id"]]
    argv.append("--brief")
    assert rah_check.main() == 1
    brief = capsys.readouterr().out.strip()
    assert brief == report["diagnosis"]["brief"]
    assert "1 mismatch" in brief and "unconfirmed" in brief
    assert "plan-0 frame 24" in brief and "expected 1, actual 2" in brief
    assert "press go" in brief and "press next" not in brief
    argv[-1] = "--submission"
    assert rah_check.main() == 1
    assert capsys.readouterr().out.strip() == report["diagnosis"]["submission"]
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: [run(1)])
    assert rah_check.main() == 0
    assert "1 verified" in capsys.readouterr().out


def test_terminal_and_offline_reports_default_to_deep(tmp_path, monkeypatch, capsys):
    project = tmp_path / "game"
    project.mkdir()
    script = project / "hero.gd"
    script.write_text("extends Node2D\nfunc move():\n    if visible:\n        position.x = 2\n")
    work = tmp_path / "scratch"
    work.mkdir()
    argv = ["check", "--project", str(project), "--work-root", str(work),
            "--reference", str(tmp_path / "good")]
    monkeypatch.setattr(sys, "argv", argv)
    monkeypatch.setattr(sys.stdout, "isatty", lambda: True)

    def execute(target, request):
        if isinstance(request, dict):
            return dict(run(), catalog=catalog())
        return [run(2 if target.project == project else 1) for _ in request]

    monkeypatch.setattr(rah_check.rah_run, "execute", execute)
    assert rah_check.main() == 1
    detail = capsys.readouterr().out
    saved, = work.glob("rah-check-*.json")
    original = saved.read_bytes()
    report = json.loads(original)
    assert detail.startswith("# Detailed gameplay QA report") and saved.name in detail
    assert "hero.gd:4" in detail and "4: position.x = 2" in detail
    assert "quick" not in report["diagnosis"] and "coverage" in report
    argv.extend(["--json", "--adaptive"])
    assert rah_check.main() == 1
    assert json.loads(capsys.readouterr().out) == report
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: pytest.fail("unexpected playback"))
    argv[:] = ["check", "--report", str(saved)]
    assert rah_check.main() == 1
    assert "Supply --project" in capsys.readouterr().out
    argv.extend(["--project", str(project)])
    assert rah_check.main() == 1
    detail = capsys.readouterr().out
    assert "3: if visible:" in detail and "4: position.x = 2" in detail
    assert "Observed at frame 24" in detail and "Hero:position:y = 0" in detail
    script.write_text("extends Node2D\nfunc move():\n    if visible:\n        position.x = 99\n")
    assert rah_check.main() == 1
    stale = capsys.readouterr().out
    assert "Excerpts omitted" in stale and "position.x = 99" not in stale
    assert "Mismatch found" in stale and saved.read_bytes() == original
    assert list(work.iterdir()) == [saved]
    report["diagnosis"]["causes"].clear()
    saved.write_text(json.dumps(report))
    assert rah_check.main() == 1
    assert "inconsistent finding groups" in capsys.readouterr().out


def test_deep_saved_exit_status_and_invalid_reports(tmp_path, monkeypatch, capsys):
    plans = tmp_path / "plans.json"
    plans.write_text(json.dumps([{"expect": [{"at": 0.4, "path": "Hero:position:x", "op": "eq", "value": 2}]}]))
    argv = ["check", "--project", "game", "--work-root", str(tmp_path), "--plans", str(plans), "--verify", "--deep"]
    monkeypatch.setattr(sys, "argv", argv)
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: [run(2)])
    assert rah_check.main() == 0
    assert "1 verified" in capsys.readouterr().out
    saved, = tmp_path.glob("rah-check-*.json")
    argv[:] = ["check", "--report", str(saved), "--deep"]
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: pytest.fail("unexpected playback"))
    assert rah_check.main() == 0
    assert "1 verified" in capsys.readouterr().out
    for flag in ("--verify", "--adaptive", "--learn", "--plans-only"):
        argv.append(flag)
        assert rah_check.main() == 1
        assert not json.loads(capsys.readouterr().out)["ok"]
        argv.pop()
    report = json.loads(saved.read_bytes())
    report["cases"][0]["expectation_results"][0]["status"] = "mismatch"
    saved.write_text(json.dumps(report))
    assert rah_check.main() == 1
    assert "inconsistent rule evidence" in capsys.readouterr().out
    for invalid in ([], {}, dict(report, case_count=2), dict(report, verification={}), dict(report, cases=[None])):
        saved.write_text(json.dumps(invalid))
        assert rah_check.main() == 1
        assert not json.loads(capsys.readouterr().out)["ok"]


def test_tick_inputs_survive_report_and_require_same_rate_on_retest(tmp_path, monkeypatch):
    path = tmp_path / "plans.json"
    events = [{"tick": 12, "action": "go"}, {"tick": 24, "action": "later"}]
    path.write_text(json.dumps([{"timeline": events, "expect": [
        {"at": 0.4, "path": "Hero:position:x", "op": "eq", "value": 1}]}]))
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: [run(2)])
    report = rah_check.check(options(tmp_path, plans=path, verify=True))
    assert report["cases"][0]["replay"]["timeline"] == events
    for key in ("brief", "submission"):
        assert "press go at 12" in report["diagnosis"][key] and "press later" not in report["diagnosis"][key]
        assert "still down" in report["diagnosis"][key]
    path.write_text(json.dumps(report))
    (tmp_path / "game").mkdir()
    (tmp_path / "game/project.godot").write_text("[physics]\ncommon/physics_ticks_per_second=61")
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: pytest.fail("launched changed rate"))
    with pytest.raises(ValueError, match="original physics rate"):
        rah_check.check(options(tmp_path, retest=path))


def test_omitted_comparisons_keep_proven_mismatches():
    issue = dict(kind="probe_divergence", severity="error")
    omitted = dict(kind="findings_omitted", omitted_kind="probe_divergence", severity="error")
    assert rah_check.verification_status([issue, omitted], []) == "mismatch"
    assert rah_check.verification_status([issue, dict(omitted, omitted_kind="runtime_error")], []) == "inconclusive"


def test_half_tick_uses_player_json_precision_instead_of_final_sample():
    at = 1 / 120
    sample = dict(ok=True, physics_fps=60, probes=[
        dict(frame=0, t=0, values={"Hero:x": 0}), dict(frame=1, t=1/60, values={"Hero:x": 1})])
    rows, failures = rah_check.evaluate([dict(at=at, path="Hero:x", op="eq", value=1)], sample, 0)
    assert rows[0]["frame"] == 0 and failures[0]["actual"] == 0


def test_invalid_events_precede_learning_discovery_and_reference(tmp_path, monkeypatch):
    path = tmp_path / "plans.json"
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: pytest.fail("launched player"))
    path.write_text(json.dumps([{}, {"duration": 1, "timeline": [{"t": 1, "key": "A"}]}]))
    with pytest.raises(ValueError, match=r"plan-1: timeline\[0\].t"):
        rah_check.check(options(tmp_path, plans=path, learn=True))
    path.write_text(json.dumps([{"timeline": [{"tick": 2, "key": "A"}]}]))
    (tmp_path / "project.godot").write_text("[physics]\ncommon/physics_ticks_per_second=120")
    with pytest.raises(ValueError, match="matching physics rates"):
        rah_check.check(options(tmp_path, plans=path, reference=tmp_path))


@pytest.mark.parametrize("switch", [["--watch", "1"], ["--learn"], ["--plans-only"]])
def test_brief_requires_one_check(monkeypatch, capsys, switch):
    monkeypatch.setattr(sys, "argv", ["check", "--project", "game", "--work-root", "scratch", "--brief", *switch])
    assert rah_check.main() == 1
    assert "--brief" in json.loads(capsys.readouterr().out)["error"]["message"]


def test_plans_only_round_trip_skips_discovery_on_replay(tmp_path, monkeypatch):
    def discover(target, request):
        assert isinstance(request, dict) and request["discover"]
        return dict(run(), catalog=catalog())

    monkeypatch.setattr(rah_check.rah_run, "execute", discover)
    plans = rah_check.check(options(tmp_path, plans_only=True))
    path = tmp_path / "plans.json"
    path.write_text(json.dumps(plans), encoding="utf8")

    def execute(target, request):
        assert request == plans
        return [run() for _ in plans]

    monkeypatch.setattr(rah_check.rah_run, "execute", execute)
    report = rah_check.check(options(tmp_path, plans=path))
    assert report["ok"] and not report["compared"]
    assert report["case_count"] == len(plans) and all("replay" not in c for c in report["cases"])


@pytest.mark.parametrize("conflict", ["verify", "plans_only", "retest", "reference"])
def test_learn_requires_a_single_trusted_source(tmp_path, monkeypatch, conflict):
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: pytest.fail("launched learner"))
    with pytest.raises(ValueError, match="--learn"):
        rah_check.check(options(tmp_path, learn=True, **{conflict: True}))


def test_learn_discovers_once_and_preserves_explicit_probes(tmp_path, monkeypatch):
    path = tmp_path / "plans.json"
    short = {"duration": 2, "probes": [{"path": "Cart:cargo", "at": [1]}]}
    inputs = {"duration": 26.549999999999997, "timeline": [{"t": 0, "action": "east"}]}
    path.write_text(json.dumps([inputs, short]), encoding="utf8")
    calls = []

    def execute(args, request):
        calls.append(request)
        if isinstance(request, dict):
            return dict(run(), catalog=catalog())
        results = []
        for plan in request:
            frames = round(plan["duration"] * 60)
            values = {}
            for probe in plan["probes"]:
                for frame in rah_check.rah_run.probe_frames(probe, 60, frames):
                    values.setdefault(frame, {})[probe["path"]] = frame
            results.append(dict(run(), frames=frames, probes=[
                {"frame": f, "t": f / 60, "values": v} for f, v in values.items()]))
        return results

    monkeypatch.setattr(rah_check.rah_run, "execute", execute)
    learned = rah_check.check(options(tmp_path, plans=path, learn=True))
    assert len(calls) == 3 and calls[0]["discover"] and calls[1] == calls[2]
    assert learned[0]["probes"][0]["at"][4] == 13.275
    assert learned[0]["timeline"] == inputs["timeline"]
    assert learned[1]["probes"] == short["probes"]
    assert all(plan["expect"] for plan in learned)
    path.write_text(json.dumps(learned), encoding="utf8")
    assert rah_check.check(options(tmp_path, plans=path, verify=True))["verification"]["verified"] == 2
    with pytest.raises(ValueError, match="existing expectations"):
        rah_check.check(options(tmp_path, plans=path, learn=True))
    assert len(calls) == 4


def expectation(at=0.5, path="Cart:cargo", op="eq", value="red"):
    return {"at": at, "path": path, "op": op, "value": value}


@pytest.mark.parametrize("plans,plans_only", [
    (None, False),
    ([{"expect": [expectation()]}], True),
    ([{"duration": 2}], False),
    ([{"expect": [expectation()]}, {"duration": 2}], False),
])
def test_verify_rejects_incomplete_checks_before_launch(tmp_path, monkeypatch, plans, plans_only):
    args = options(tmp_path, verify=True, plans_only=plans_only)
    if plans is not None:
        args.plans = tmp_path / "plans.json"
        args.plans.write_text(json.dumps(plans), encoding="utf8")
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: pytest.fail("launched incomplete check"))
    with pytest.raises(ValueError, match="--verify"):
        rah_check.check(args)


def test_verify_counts_cases_and_prioritizes_inconclusive_evidence(tmp_path, monkeypatch):
    path = tmp_path / "plans.json"
    rule = expectation(0.4, "Hero:position:x", "eq", 1)
    plan = {"duration": 2, "expect": [rule]}
    missing = dict(plan, expect=[rule, expectation()])
    wrong_type = dict(plan, expect=[rule, expectation(0.4, "Hero:position:y", "eq", False)])
    path.write_text(json.dumps([plan, plan, missing, wrong_type, plan]), encoding="utf8")
    results = [run(1), run(), run(), run(), dict(run(), errors=[{"message": "bad script"}])]
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: results)
    report = rah_check.check(options(tmp_path, plans=path, verify=True))
    assert not report["ok"]
    assert [case["verification"] for case in report["cases"]] == [
        "verified", "mismatch", "inconclusive", "inconclusive", "inconclusive"]
    assert report["verification"] == {"verified": 1, "mismatch": 1, "inconclusive": 3, "unchecked": 0}


def test_verify_retest_requires_expectations_only_for_selected_cases(tmp_path, monkeypatch):
    path = tmp_path / "plans.json"
    rule = expectation(0.4, "Hero:position:x", "eq", 1)
    path.write_text(json.dumps([{"duration": 2, "expect": [rule]}, {"duration": 2}]), encoding="utf8")
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: [run(), run()])
    initial = rah_check.check(options(tmp_path, plans=path))
    checked, unchecked = initial["cases"]
    saved = tmp_path / "check.json"
    saved.write_text(json.dumps(initial), encoding="utf8")
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: pytest.fail("launched mixed retest"))
    with pytest.raises(ValueError, match="expect"):
        rah_check.check(options(tmp_path, verify=True, retest=saved, case=[checked["name"], unchecked["name"]]))

    def execute(target, request):
        assert len(request) == 1
        return [dict(run(1), warnings=[{"message": "advisory"}])]

    monkeypatch.setattr(rah_check.rah_run, "execute", execute)
    report = rah_check.check(options(tmp_path, verify=True, retest=saved))
    assert report["ok"] and report["warning_cases"] == 1
    assert report["verification"] == {"verified": 1, "mismatch": 0, "inconclusive": 0, "unchecked": 0}
    case, = report["cases"]
    assert case["name"] == checked["name"] and case["verification"] == "verified"


def test_verify_rejects_missing_result_row(tmp_path, monkeypatch):
    path = tmp_path / "plans.json"
    plan = {"duration": 2, "expect": [expectation(0.4, "Hero:position:x", "eq", 1)]}
    path.write_text(json.dumps([plan, plan]), encoding="utf8")
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: [run(1)])
    with pytest.raises(ValueError, match="incomplete batch"):
        rah_check.check(options(tmp_path, plans=path, verify=True))


def test_clean_reference_comparison_without_expectations_is_unchecked(tmp_path, monkeypatch):
    path = tmp_path / "plans.json"
    plan = {"duration": 2, "probes": [{"path": "Hero:position:x", "at": [0.2, 0.4]}]}
    path.write_text(json.dumps([plan]), encoding="utf8")
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: [run()])
    report = rah_check.check(options(tmp_path, plans=path, reference=tmp_path / "good"))
    assert report["ok"] and report["compared"]
    assert report["cases"][0]["verification"] == "unchecked"
    assert report["verification"] == {"verified": 0, "mismatch": 0, "inconclusive": 0, "unchecked": 1}


def test_reference_divergence_is_a_mismatch_not_a_broken_run(tmp_path, monkeypatch):
    path = tmp_path / "plans.json"
    rule = expectation(0.4, "Hero:position:x", "eq", 1)
    path.write_text(json.dumps([{"expect": [rule]}]), encoding="utf8")
    good = tmp_path / "good"
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda args, _: [run(int(args.project == good))])
    report = rah_check.check(options(tmp_path, reference=good, plans=path, verify=True))
    assert not report["ok"] and report["verification"]["mismatch"] == 1
    assert {f["kind"] for f in report["cases"][0]["findings"]} == {"expectation_failed", "probe_divergence"}


def test_duplicate_fields_cannot_hide_a_rule(tmp_path, monkeypatch):
    path = tmp_path / "plans.json"
    path.write_text('[{"expect":[],"expect":[{"at":0,"path":"Hero:x","op":"eq","value":0}]}]', encoding="utf8")
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: pytest.fail("launched ambiguous input"))
    with pytest.raises(ValueError, match="duplicate JSON field: expect"):
        rah_check.check(options(tmp_path, plans=path, verify=True))


def test_retest_rejects_lost_rule(tmp_path, monkeypatch):
    path = tmp_path / "plans.json"
    path.write_text(json.dumps([{"expect": [expectation(), expectation(0.6)]}]), encoding="utf8")
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: [run()])
    report = rah_check.check(options(tmp_path, plans=path, verify=True))
    report["cases"][0]["replay"]["expect"].pop()
    path.write_text(json.dumps(report), encoding="utf8")
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: pytest.fail("launched incomplete retest"))
    with pytest.raises(ValueError, match="missing original expectations"):
        rah_check.check(options(tmp_path, retest=path, verify=True))


@pytest.mark.parametrize("expect", [
    None, {}, [], [None], [expectation()] * 129,
    *[[{k: v for k, v in expectation().items() if k != field}] for field in expectation()],
    [dict(expectation(), extra=True)],
    [expectation(at=True)], [expectation(at="0.5")], [expectation(at=-0.01)],
    [expectation(at=1.01)], [expectation(at=float("nan"))], [expectation(at=float("inf"))],
    [expectation(path="")], [expectation(path=1)], [expectation(op="equals")],
    [expectation(value=[])], [expectation(op="ne", value={})],
    [expectation(op="lt", value=True)], [expectation(op="ge", value="3")],
    [expectation(op="contains", value=1)], [expectation(op="contains", value="")],
])
def test_invalid_expectations_refused_before_launch(tmp_path, monkeypatch, expect):
    path = tmp_path / "plans.json"
    path.write_text(json.dumps([{"duration": 1, "expect": expect}]), encoding="utf8")
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *args: pytest.fail("launched invalid plan"))
    with pytest.raises(ValueError):
        rah_check.check(options(tmp_path, plans=path))


def test_expectations_add_probes_and_round_at_actual_physics_rate(tmp_path, monkeypatch):
    path = tmp_path / "plans.json"
    ordinary = {"duration": 2, "probes": [{"path": "Hero:position:x", "at": [0.2, 0.4]}]}
    rules = [expectation(at=0, value=None), expectation(at=0.125), expectation(at=1, value="blue")]
    plan = {"duration": 1, "fps": 60, "probes": [{"path": "Cart:cargo", "at": [0.5]}],
            "expect": rules + [expectation(at=0.125, path="HUD:text", op="contains", value="red")] * 125}
    path.write_text(json.dumps([ordinary, plan]), encoding="utf8")

    def execute(target, request):
        unchanged, native = request
        assert unchanged == ordinary and "expect" not in native
        samples = {(p["path"], frame) for p in native["probes"]
                   for frame in rah_check.rah_run.probe_frames(p, 20, 20)}
        assert {("Cart:cargo", 0), ("Cart:cargo", 3), ("Cart:cargo", 10),
                ("Cart:cargo", 20), ("HUD:text", 3)} <= samples
        return [run(), dict(run(), physics_fps=20, frames=20, probes=[
            {"frame": 0, "t": 0, "values": {"Cart:cargo": None}},
            {"frame": 3, "t": 0.15, "values": {"Cart:cargo": "red", "HUD:text": "Got red cargo"}},
            {"frame": 10, "t": 0.5, "values": {"Cart:cargo": "green"}},
            {"frame": 20, "t": 1, "values": {"Cart:cargo": "blue"}},
        ])]

    monkeypatch.setattr(rah_check.rah_run, "execute", execute)
    report = rah_check.check(options(tmp_path, plans=path))
    assert report["ok"] and report["case_count"] == 2
    assert [case["verification"] for case in report["cases"]] == ["unchecked", "verified"]
    assert report["verification"] == {"verified": 1, "mismatch": 0, "inconclusive": 0, "unchecked": 1}
    case = report["cases"][1]
    assert case["expectation_count"] == 128 and case["expectation_failures"] == 0
    assert case["expectation_results"][:3] == [
        {"frame": 0, "status": "pass", "actual": None},
        {"frame": 3, "status": "pass", "actual": "red"},
        {"frame": 20, "status": "pass", "actual": "blue"},
    ]
    assert case["inputs"]["expect"] == plan["expect"]
    assert report["probe_sets"][case["probe_set"]] == plan["probes"]


@pytest.mark.parametrize("verify", [False, True])
def test_rejected_command_is_not_a_gameplay_mismatch(tmp_path, monkeypatch, verify):
    path = tmp_path / "plans.json"
    path.write_text(json.dumps([{"expect": [expectation()]}]), encoding="utf8")
    refused = rah_check.rah_run.failure("bad_argument", "invalid timeline.action")
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: [refused])
    report = rah_check.check(options(tmp_path, plans=path, verify=verify))
    case, = report["cases"]
    assert not report["ok"] and report["error_cases"] == 1
    assert [f["kind"] for f in case["findings"]] == ["invalid_run"]
    assert case["expectation_results"] == [{"frame": None, "status": "invalid_run"}]
    assert case["expectation_failures"] == 0
    assert case["verification"] == "inconclusive"
    assert report["verification"] == {"verified": 0, "mismatch": 0, "inconclusive": 1, "unchecked": 0}


def test_expectation_between_repeating_probes(tmp_path, monkeypatch):
    path = tmp_path / "plans.json"
    plan = {"probes": [{"path": "Cart:cargo", "every": 1}], "expect": [expectation()]}
    path.write_text(json.dumps([plan]), encoding="utf8")

    def execute(_, request):
        assert request[0]["probes"] == [*plan["probes"], {"path": "./Cart:cargo", "at": [0.5]}]
        return [dict(run(), probes=[{"frame": 30, "t": 0.5, "values": {"./Cart:cargo": "red"}}])]

    monkeypatch.setattr(rah_check.rah_run, "execute", execute)
    report = rah_check.check(options(tmp_path, plans=path))
    assert report["ok"]
    assert report["cases"][0]["expectation_results"][0]["actual"] == "red"


@pytest.mark.parametrize("op,expected,actual,reason", [
    ("eq", 1, 1.25, None), ("ne", 1, 1.25, "mismatch"),
    ("eq", 10**12, 10**12 + 1, "mismatch"), ("ne", 10**12, 10**12 + 1, None),
    ("eq", False, False, None), ("ne", None, None, "mismatch"), ("ne", "red", "blue", None),
    ("ne", None, 0, None), ("eq", None, False, "mismatch"), ("ne", "red", "<absolute path>", "redacted"),
    ("eq", 1, True, "type"), ("ne", True, 2, "type"), ("ne", 1, "1", "type"),
    ("lt", 2, 1, None), ("lt", 2, 2, "mismatch"), ("le", 2, 2, None), ("le", 2, 3, "mismatch"),
    ("gt", 2, 3, None), ("gt", 2, 2, "mismatch"), ("ge", 2, 2, None), ("ge", 2, 1, "mismatch"),
    ("lt", 2, True, "type"), ("contains", "red", "blue", "mismatch"), ("contains", "1", 1, "type"),
])
def test_expectation_comparisons(tmp_path, monkeypatch, op, expected, actual, reason):
    path = tmp_path / "plans.json"
    rule = expectation(0.4, "Hero:position:x", op, expected)
    path.write_text(json.dumps([{"duration": 2, "expect": [rule]}]), encoding="utf8")
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda target, request: [run(actual)])
    report = rah_check.check(options(tmp_path, plans=path, tolerance=0.25))
    case, = report["cases"]
    assert report["ok"] is (reason is None)
    assert type(case["expectation_count"]) is type(case["expectation_failures"]) is int
    assert case["expectation_count"] == 1 and case["expectation_failures"] == int(reason is not None)
    if reason:
        issue, = case["findings"]
        assert (issue["kind"], issue["severity"], issue["reason"]) == ("expectation_failed", "error", reason)
        assert (issue["path"], issue["frame"], issue["op"]) == (rule["path"], 24, op)
        assert (issue["expected"], issue["actual"]) == (expected, actual)


def test_missing_expectation_samples_are_errors_even_for_null(tmp_path, monkeypatch):
    path = tmp_path / "plans.json"
    rules = [expectation(0.2, value=None), expectation(0.5, "Hero:position:x", "ne", 1),
             expectation(0.4, "Hero:position:x", "eq", 0)]
    path.write_text(json.dumps([{"duration": 2, "expect": rules}]), encoding="utf8")
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda target, request: [run()])
    report = rah_check.check(options(tmp_path, plans=path))
    assert not report["ok"] and report["error_cases"] == 1
    case, = report["cases"]
    assert case["expectation_count"] == 3 and case["expectation_failures"] == 2
    assert {(f["path"], f["frame"], f["reason"]) for f in case["findings"]} == {
        ("Cart:cargo", 12, "missing"), ("Hero:position:x", 30, "missing")}
    assert all("actual" in f and "expected" in f for f in case["findings"])


def test_retest_keeps_expectations_after_repair_and_explicit_clean_selection(tmp_path, monkeypatch):
    path = tmp_path / "plans.json"
    rule = expectation(0.4, "Hero:position:x", "eq", 1)
    path.write_text(json.dumps([{"duration": 2, "expect": [rule]}]), encoding="utf8")
    calls = []

    def execute(target, request):
        assert "expect" not in request[0]
        calls.append(request)
        return [run(int(len(calls) == 2))]

    monkeypatch.setattr(rah_check.rah_run, "execute", execute)
    initial = rah_check.check(options(tmp_path, plans=path))
    assert not initial["ok"]
    saved = tmp_path / "check.json"
    saved.write_text(json.dumps(initial), encoding="utf8")
    repaired = rah_check.check(options(tmp_path, retest=saved))
    case, = repaired["cases"]
    assert repaired["ok"] and case["expectation_count"] == 1 and case["expectation_failures"] == 0
    saved.write_text(json.dumps(repaired), encoding="utf8")
    regression = rah_check.check(options(tmp_path, retest=saved, case=[case["name"]]))
    assert not regression["ok"] and regression["cases"][0]["findings"] == initial["cases"][0]["findings"]
    assert calls[0] == calls[1] == calls[2]


@pytest.mark.parametrize("ratio,expected", [(0.707, 0), (1, 1)])
def test_combined_speed_is_only_a_hint(tmp_path, monkeypatch, ratio, expected):
    def execute(target, request):
        if isinstance(request, dict):
            return dict(run(), catalog=catalog())
        results = []
        for plan in request:
            actions = {e["action"] for e in plan["timeline"]}
            step = ratio if len(actions) == 2 else 1
            results.append(run(step * ("east" in actions), step * ("north" in actions)))
        return results

    monkeypatch.setattr(rah_check.rah_run, "execute", execute)
    report = rah_check.check(options(tmp_path))
    assert report["ok"] and report["warning_cases"] == expected
    if expected:
        issue, = [f for c in report["cases"] for f in c["findings"]]
        assert issue["kind"] == "combined_motion" and issue["script"] == "res://hero.gd"
        assert issue["ratio"] == pytest.approx(2 ** 0.5)


def test_spawn_offsets_do_not_count_as_motion():
    cases = rah_check.generate(["east", "north"], ["Hero:position:x", "Hero:position:y"], 4)
    results = [run(), run(1, 0), run(0, 1), run(1, 1)]
    for result in results:
        result["probes"][0]["values"] = result["probes"][1]["values"]
    assert not list(rah_check.movement_findings(cases, results))


@pytest.mark.parametrize("change_at,expected", [(0.4, False), (1.2, False), (1.6, True), (None, False)])
def test_paused_input_requires_a_matching_control_through_resume(change_at, expected):
    cases = rah_check.generate(["east", "pause", "use"], ["Hero:position:x"])
    control, tapped = [c for c in cases if c["name"].startswith(("pause:", "paused_input:"))]
    events = tapped["plan"]["timeline"]
    assert [e for e in events if e["action"] != "use"] == control["plan"]["timeline"]
    assert [e["t"] for e in events if e["action"] == "use"] == [0.9, 1.0]
    baseline, actual = run(), run()
    for t in (0.8, 1.2, 1.6):
        for result in (baseline, actual):
            changed = result is actual and change_at is not None and t >= change_at
            result["probes"].append({"frame": round(60 * t), "t": t, "values": {"Hero:x": int(changed)}})
    found = list(rah_check.paused_input_findings([control, tapped], [baseline, actual], 0))
    assert bool(found) == expected
    if expected:
        assert found[0][1]["action"] == "use" and found[0][1]["severity"] == "warning"


@pytest.mark.parametrize("mode", ["automatic", "both", "candidate_only", "explicit"])
def test_transient_node_retry_is_bounded_and_keeps_regressions(tmp_path, monkeypatch, mode):
    args = options(tmp_path, limit=1)
    if mode in ("both", "candidate_only"):
        args.reference = tmp_path / "good"
    paths = ["Hero:position:x", "Splash:text"]
    if mode == "explicit":
        args.plans = tmp_path / "plans.json"
        args.plans.write_text(json.dumps([rah_check.generate([], paths)[0]["plan"]]), encoding="utf8")
    retries = []

    def execute(target, request):
        if isinstance(request, dict):
            return dict(run(), catalog=dict(catalog(), paths=paths))
        if len(request[0]["probes"]) == 1:
            retries.append(target.project)
            return [run()]
        if mode == "candidate_only" and target.project == args.reference:
            return [run()]
        return [rah_check.rah_run.failure("bad_argument", "invalid probe: Splash:text")]

    monkeypatch.setattr(rah_check.rah_run, "execute", execute)
    report = rah_check.check(args)
    assert report["ok"] == (mode in ("automatic", "both"))
    assert len(retries) == {"automatic": 1, "both": 2}.get(mode, 0)
    if retries:
        case, = report["cases"]
        assert case["findings"][0]["kind"] == "probe_unavailable"
        assert [p["path"] for p in case["replay"]["probes"]] == ["Hero:position:x"]
        args.retest = tmp_path / "previous.json"
        args.retest.write_text(json.dumps(report), encoding="utf8")
        assert not rah_check.check(args)["ok"]
        assert len(retries) == {"automatic": 1, "both": 2}[mode]


def test_retest_restores_motion_controls_and_detects_repair(tmp_path, monkeypatch):
    calls = []
    repaired = False

    def execute(target, request):
        if isinstance(request, dict):
            assert not calls
            return dict(run(), catalog=catalog())
        calls.append(request)
        results = []
        for plan in request:
            actions = {event["action"] for event in plan["timeline"]}
            step = 0.707 if repaired and len(actions) == 2 else 1
            results.append(run(step * ("east" in actions), step * ("north" in actions)))
        return results

    monkeypatch.setattr(rah_check.rah_run, "execute", execute)
    initial = rah_check.check(options(tmp_path))
    saved = tmp_path / "check.json"
    saved.write_text(json.dumps(initial), encoding="utf8")
    args = options(tmp_path, retest=saved)
    repeat = rah_check.check(args)
    assert repeat["case_count"] == 4 < initial["case_count"]
    assert repeat["retest"] and repeat["warning_cases"] == 1
    assert repeat["cases"][-1]["findings"] == initial["cases"][3]["findings"]
    repaired = True
    fixed = rah_check.check(args)
    assert fixed["ok"] and not fixed["warning_cases"] and calls[1] == calls[2]
    saved.write_text(json.dumps(fixed), encoding="utf8")
    with pytest.raises(ValueError, match="no previous findings"):
        rah_check.check(args)
    args.case = ["single:east"]
    assert rah_check.check(args)["case_count"] == 1
    args.case = ["absent"]
    with pytest.raises(ValueError, match="unknown"):
        rah_check.check(args)


def test_group_replay_keeps_original_oracle_and_reports_omissions(tmp_path, monkeypatch):
    calls = []
    value = 2

    def execute(target, request):
        calls.append(request)
        return [run(value) for _ in request]

    monkeypatch.setattr(rah_check.rah_run, "execute", execute)
    plans = tmp_path / "plans.json"
    plans.write_text(json.dumps([
        {"duration": 2, "expect": [{"at": 0.4, "path": "Hero:position:x", "op": "eq", "value": x}]}
        for x in (1, 2, 1)
    ]), encoding="utf8")
    initial = rah_check.check(options(tmp_path, plans=plans, verify=True))
    assert not initial["ok"] and initial["verification"]["mismatch"] == 2
    group, = initial["groups"]
    assert group["cases"] == ["plan-0", "plan-2"]
    saved = tmp_path / "check.json"
    saved.write_text(json.dumps(initial), encoding="utf8")
    args = options(tmp_path, retest=saved, group=[group["id"]], verify=True)
    broken = rah_check.check(args)
    assert not broken["ok"] and broken["verification"]["mismatch"] == 2
    value = 1
    fixed = rah_check.check(args)
    assert fixed["ok"] and fixed["verification"]["verified"] == 2 and not fixed["groups"]
    assert fixed["not_rerun"] == ["plan-1"]
    assert "1 not rerun" in fixed["diagnosis"]["brief"]
    assert calls[1] == calls[2] == [calls[0][0], calls[0][2]]
    saved.write_text(json.dumps(fixed), encoding="utf8")
    single = rah_check.check(options(tmp_path, retest=saved, case=["plan-2"], verify=True))
    assert single["not_rerun"] == ["plan-1", "plan-0"]
    # The same edit broke the omitted control. A focused pass is local.
    assert rah_check.check(options(tmp_path, plans=plans, verify=True))["verification"]["mismatch"] == 1


def test_group_selection_unions_cases_in_report_order_and_requires_controls():
    rows = [{"name": n, "actions": actions, "kind": kind, "replay": {"duration": 1}}
            for n, actions, kind in [("idle", [], "idle"), ("single:a", ["a"], "single"),
                                     ("single:b", ["b"], "single"), ("both", ["a", "b"], "pair")]]
    report = dict(compared=False, tolerance=0, cases=rows,
                  groups=[dict(id="a", cases=["both"]), dict(id="b", cases=["both", "single:a"])])
    selected = rah_check.select_cases(report, None, False, 0, ["b", "a"])
    assert [c["name"] for c in selected] == [c["name"] for c in rows]
    rows.pop(0)
    with pytest.raises(ValueError, match="missing controls"):
        rah_check.select_cases(report, None, False, 0, ["a"])


def test_bad_group_never_falls_back_to_all_findings(tmp_path, monkeypatch):
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda *_: pytest.fail("launched player"))
    with pytest.raises(ValueError, match="--retest"):
        rah_check.check(options(tmp_path, group=["a"]))
    saved = tmp_path / "check.json"
    report = dict(compared=False, tolerance=1e-5, cases=[dict(name="one", findings=[{}])])
    valid = dict(id="a", cases=["one"])
    for groups in (None, [], [valid, valid], [dict(id="a", cases=[])], [dict(id="a", cases=["absent"])],
                   [dict(id="other", cases=["one"])]):
        saved.write_text(json.dumps(dict(report, groups=groups)), encoding="utf8")
        with pytest.raises(ValueError, match="group|case"):
            rah_check.check(options(tmp_path, retest=saved, group=["a"]))


def test_retest_restores_only_matching_pause_control(tmp_path, monkeypatch):
    def execute(target, request):
        if isinstance(request, dict):
            return dict(run(), catalog=dict(catalog(), actions=["east", "pause", "use"]))
        return [run() for plan in request]

    monkeypatch.setattr(rah_check.rah_run, "execute", execute)
    report = rah_check.check(options(tmp_path, limit=16))
    name = "paused_input:east+pause+use"
    subset = rah_check.select_cases(report, [name], False, 1e-5)
    assert [case["name"] for case in subset] == ["pause:east+pause", name]
    report["cases"] = [case for case in report["cases"] if case["name"] == name]
    with pytest.raises(ValueError, match="missing controls"):
        rah_check.select_cases(report, [name], False, 1e-5)


def test_retest_matches_reference_and_tolerance(tmp_path, monkeypatch):
    args = options(tmp_path, reference=tmp_path / "good", tolerance=0.2)
    calls = []

    def execute(target, request):
        if isinstance(request, dict):
            return dict(run(), catalog=catalog())
        calls.append(request)
        return [run(int(target.project == args.project and not plan["timeline"])) for plan in request]

    monkeypatch.setattr(rah_check.rah_run, "execute", execute)
    saved = tmp_path / "check.json"
    saved.write_text(json.dumps(rah_check.check(args)), encoding="utf8")
    with pytest.raises(ValueError, match="comparison"):
        rah_check.check(options(tmp_path, retest=saved))
    with pytest.raises(ValueError, match="tolerance"):
        rah_check.check(options(tmp_path, retest=saved, reference=args.reference))
    args.retest = saved
    report = rah_check.check(args)
    assert not report["ok"] and report["difference_cases"] == report["case_count"] == 1
    assert calls[2] == calls[3] == calls[0][:1]


def test_adaptive_uses_reference_traces_and_one_shared_schedule(tmp_path, monkeypatch):
    args = options(tmp_path, reference=tmp_path / "good", adaptive=True)
    calls = []

    def execute(target, request):
        if isinstance(request, dict):
            return dict(run(), catalog=catalog())
        calls.append((target.project, request))
        return [run(int(target.project == args.project)) for _ in request]

    def adapt(cases, runs, room):
        assert room > 0 and len(runs) == len(cases)
        assert all(row["probes"][-1]["values"]["Hero:position:x"] == 0 for row in runs)
        return [dict(cases[0], name="longer", kind="sequence", plan=dict(cases[0]["plan"], duration=3))]

    monkeypatch.setattr(rah_check.rah_run, "execute", execute)
    monkeypatch.setattr(rah_check, "adapt", adapt)
    report = rah_check.check(args)
    assert report["adaptive_cases"] == 1 and report["case_count"] <= args.limit
    assert [target for target, _ in calls] == [args.reference, args.project] * 2
    assert calls[0][1] == calls[1][1] and calls[2][1] == calls[3][1] and calls[2][1][0]["duration"] == 3
    assert report["difference_cases"] == report["case_count"]


def test_adaptive_retries_transient_probes_before_choosing_routes(tmp_path, monkeypatch):
    args = options(tmp_path, adaptive=True)
    missing = "Pickup:visible"

    def execute(target, request):
        if isinstance(request, dict):
            return dict(run(), catalog=dict(catalog(), paths=[*catalog()["paths"], missing]))
        return [rah_check.rah_run.failure("bad_argument", "invalid probe: " + missing)
                if plan["probes"][-1]["path"] == missing else run() for plan in request]

    def adapt(cases, runs, room):
        assert all(row["ok"] for row in runs)
        assert all(len(case["plan"]["probes"]) == 2 for case in cases)
        return []

    monkeypatch.setattr(rah_check.rah_run, "execute", execute)
    monkeypatch.setattr(rah_check, "adapt", adapt)
    report = rah_check.check(args)
    assert report["warning_cases"] == report["case_count"] > 4
    replay = rah_check.select_cases(report, [], False, args.tolerance)
    assert all(c["plan"]["probes"][-1]["path"] == missing for c in replay)


def test_no_catalog_or_runtime_failure_stops_before_batch(tmp_path, monkeypatch):
    for result, kind in [(run(), "no_catalog"),
                         (dict(run(), ok=False, errors=[{"message": "bad script"}]), "runtime_error")]:
        monkeypatch.setattr(rah_check.rah_run, "execute", lambda target, request: result)
        report = rah_check.check(options(tmp_path))
        assert not report["ok"] and report["stage"] == "discovery"
        assert report["findings"][0]["kind"] == kind


@pytest.mark.parametrize("raw", ["{}", "[]", "[null]", '[{"discover":1}]'])
def test_invalid_plans_refused_before_launch(tmp_path, raw):
    path = tmp_path / "plans.json"
    path.write_text(raw, encoding="utf8")
    with pytest.raises(ValueError):
        rah_check.check(options(tmp_path, plans=path))
    with pytest.raises(ValueError, match="different reference"):
        rah_check.check(options(tmp_path, reference=tmp_path / "game"))


def repair_suite(tmp_path):
    project = tmp_path / "game"
    project.mkdir()
    (project / "project.godot").write_text("config_version=5")
    path = tmp_path / "plans.json"
    path.write_text(json.dumps([{"duration": 2, "expect": [expectation(0.4, "Hero:position:" + axis, "eq", 0)]}
                                for axis in ("x", "y")]))
    return options(tmp_path, plans=path, verify=True, watch=4)


def test_repair_command_uses_original_rules_and_fresh_controls(tmp_path, monkeypatch, capsys):
    args = repair_suite(tmp_path)
    calls = []
    values = iter([run(), run(y=2), run(y=1), run(), run(x=3), run(), run()])

    def execute(target, plans):
        calls.append([plan["probes"][0]["path"][-1] for plan in plans])
        return [next(values) for _ in plans]

    monkeypatch.setattr(rah_check.rah_run, "execute", execute)
    saved = tmp_path / "before.json"
    saved.write_text(json.dumps(rah_check.check(args)))
    monkeypatch.chdir(tmp_path)
    monkeypatch.setattr(sys, "argv", ["rah_check", "--project", "game", "--work-root", "scratch",
                                      "--repair", "before.json"])
    assert rah_check.main() == 1
    partial = json.loads(capsys.readouterr().out)
    assert partial["repair"]["remaining"] == ["plan-1"]
    assert partial["repair"]["untested"] == partial["not_rerun"] == ["plan-0"]
    assert rah_check.main() == 1
    regression = json.loads(capsys.readouterr().out)
    assert regression["repair"]["fixed"] == ["plan-1"]
    assert regression["repair"]["regressions"] == ["plan-0"]
    assert rah_check.main() == 0
    complete = json.loads(capsys.readouterr().out)
    assert complete["repair"]["verified"] and complete["repair"]["untested"] == []
    assert calls == [["x", "y"], ["y"], ["y"], ["x"], ["y"], ["x"]]
    saved.write_text(json.dumps(partial))
    assert rah_check.main() == 1
    assert json.loads(capsys.readouterr().out)["error"]["code"] == "bad_argument"


def test_watch_discards_unstable_runs_and_follows_regressions(tmp_path, monkeypatch):
    args = repair_suite(tmp_path)
    reports, calls = [], []
    clock = iter(range(20))
    monkeypatch.setattr(rah_check.time, "monotonic", lambda: next(clock) / 10)
    monkeypatch.setattr(rah_check.time, "sleep", lambda _: None)
    stamps = iter([1, 1, None, 2, 2, 3, 3, 3, 3, 4, 4, 4])

    def stamp(project):
        value = next(stamps)
        if value is None:
            raise FileNotFoundError
        return value

    def execute(target, plans):
        calls.append(len(plans))
        return [[run(), run(y=2)], [run()], [run()], [run()], [run(x=1)], [run(), run()]][len(calls) - 1]

    monkeypatch.setattr(rah_check, "project_stamp", stamp)
    monkeypatch.setattr(rah_check, "emit", reports.append)
    monkeypatch.setattr(rah_check.rah_run, "execute", execute)
    assert rah_check.watch(args) == 0
    assert calls == [2, 1, 1, 1, 1, 2]
    assert len(reports) == 3 and reports[1]["repair"]["regressions"] == ["plan-0"]
    assert reports[2]["focused_cases"] == ["plan-0", "plan-1"] and reports[2]["repair"]["verified"]


def test_watch_recovery_does_not_invent_before_evidence(tmp_path, monkeypatch):
    args = repair_suite(tmp_path)
    reports = []
    source = args.project / "main.gd"
    monkeypatch.setattr(rah_check, "emit", reports.append)
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda target, plans: [
        run() if source.exists() else rah_check.rah_run.failure("invalid", "missing script") for _ in plans])
    monkeypatch.setattr(rah_check.time, "sleep", lambda _: source.touch() if not source.exists() else None)
    assert rah_check.watch(args) == 0
    assert reports[1]["ok"] and not reports[1]["repair"]["verified"]
    assert reports[1]["repair"]["inconclusive"] == ["plan-0", "plan-1"]


def test_watch_expires_without_retesting_an_unchanged_project(tmp_path, monkeypatch):
    args = repair_suite(tmp_path)
    reports = []
    clock = iter([0, 1, 4])
    monkeypatch.setattr(rah_check.time, "monotonic", lambda: next(clock))
    monkeypatch.setattr(rah_check.time, "sleep", lambda _: None)
    monkeypatch.setattr(rah_check, "emit", reports.append)
    monkeypatch.setattr(rah_check.rah_run, "execute", lambda target, plans: [run(x=1), run()])
    assert rah_check.watch(args) == 1
    assert len(reports) == 2 and reports[1]["error"]["code"] == "watch_timeout"
