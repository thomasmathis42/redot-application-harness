"""Grouping is a summary. The original findings remain the replay evidence."""

from copy import deepcopy
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from rah_diagnose import diagnose  # noqa: E402
from rah_groups import brief_report, consolidated_diagnosis, group_findings  # noqa: E402


def mismatch(frame, path, expected, actual):
    return dict(kind="expectation_failed", reason="mismatch", op="eq", frame=frame,
                path=path, expected=expected, actual=actual)


def test_clean_report_and_recurring_edits():
    clean = dict(name="idle", findings=[])
    assert group_findings([clean], {}) == []
    cases = [dict(name="west", findings=[mismatch(30, "Label:text", "red 0", "red 1")]), clean,
             dict(name="east", findings=[mismatch(20, "Label:text", "blue 0", "blue 1"),
                                         mismatch(40, "Label:text", "blue 1", "blue 0")])]
    edit, reverse = group_findings(cases, {})
    assert edit["cases"] == ["west", "east"] and edit["count"] == 2
    assert edit["members"] == {"west": [0], "east": [0]}
    assert reverse["members"] == {"east": [1]}
    assert reverse["cases"] == ["east"] and reverse["count"] == 1
    assert edit["id"] != reverse["id"]


def test_counter_edit_does_not_absorb_other_fields_or_unrelated_cases():
    clock = mismatch(40, "Board:text", "18s power 80", "17s power 80")
    power = mismatch(40, "Board:text", "18s power 80", "18s power 70")
    cases = [dict(name="idle", findings=[clock]), dict(name="power", findings=[power]),
             dict(name="ride", findings=[mismatch(40, "Cab:rider", 0, -1), clock])]
    assert [g["cases"] for g in group_findings(cases, {})] == [["idle"], ["power"], ["ride"]]


def test_brief_keeps_diagnostic_details_and_simultaneous_flags():
    from rah_causes import probable_causes

    cases = [dict(name="run", findings=[
        dict(mismatch(10, "Score:value", 1, 2), severity="error"),
        dict(mismatch(10, "Stop:served", False, True), severity="error"),
        dict(kind="early_exit", severity="warning", frame=15, planned_frames=100)])]
    groups = group_findings(cases, {})
    brief = brief_report(cases, probable_causes(cases, groups), groups, {"mismatch": 1}, [])
    assert "Stop:served expected false, actual true" in brief
    assert "early exit planned frames 100" in brief


def test_brief_labels_a_later_state_sample_that_confirms_the_display():
    from rah_causes import probable_causes

    cases = [dict(name="drive", findings=[
        dict(mismatch(24, "HUD:text", "Power 80", "Power 40"), severity="error"),
        dict(mismatch(48, "Car:charge", 80, 40), severity="error"),
        dict(mismatch(48, "HUD:text", "Power 80", "Power 40"), severity="error")])]
    groups = group_findings(cases, {})
    brief = brief_report(cases, probable_causes(cases, groups), groups, {"mismatch": 1}, [])
    assert len(brief.splitlines()) == 2
    assert "drive frame 24" in brief and "frame 48 Car:charge expected 80, actual 40" in brief


def test_simultaneous_properties_and_later_samples_keep_original_site_indices():
    cases = [dict(name="throw", findings=[mismatch(40, "Ball:height", 2, 6),
                                          mismatch(10, "Ball:height", 1, 3),
                                          mismatch(10, "Ring:hit", True, False),
                                          mismatch(10, "Score:text", "1", "0")])]
    sites = [dict(script="res://scene.gd", function="throw_ball", line=i) for i in range(1, 5)]
    locations = {("throw", 0): [sites[3]], ("throw", 1): sites[:1], ("throw", 2): sites[:3]}
    original = deepcopy(cases)
    group, = group_findings(cases, locations)
    assert group["count"] == 4 and group["cases"] == ["throw"]
    assert group["first"] == dict(case="throw", **cases[0]["findings"][1])
    assert group["sites"] == sites[:3] and group["label"]
    assert cases == original and group_findings(cases, locations) == [group]


def test_distinguish_motion_events_despite_shared_script_and_paths():
    def motion(name, frame, extra=False):
        rows = [mismatch(frame, "Ball:position:x", 0, 1), mismatch(frame, "Ball:speed", 1, 3)]
        if extra:
            rows.append(mismatch(frame, "Ball:position:y", 0, -1))
        return dict(name=name, findings=rows)

    cases = [motion("roll", 12), motion("slide", 12, True), motion("bounce", 48),
             dict(name="jump", findings=[mismatch(12, "Ball:speed", 1, 3),
                                         mismatch(12, "Ball:airborne", False, True)])]
    sites = {(c["name"], i): [dict(script="res://ball.gd", function="tick", line=9)]
             for c in cases for i in range(len(c["findings"]))}
    groups = group_findings(cases, sites)
    assert [g["cases"] for g in groups] == [["roll", "slide"], ["bounce"], ["jump"]]
    assert [g["count"] for g in groups] == [5, 2, 2]


def test_diagnostics_and_missing_samples_are_not_value_mismatches():
    error = dict(kind="runtime_error", message="missing node", file="res://scene.gd", line=8)
    failure = mismatch(0, "Scene:value", 1, 0)
    cases = [dict(name="reset", findings=[error, dict(error, line=12), failure,
                                          dict(failure, reason="missing", actual=None)]),
             dict(name="load", findings=[dict(error, frame=5)])]
    groups = group_findings(cases, {})
    assert [g["count"] for g in groups] == [2, 1, 1, 1]
    assert groups[0]["first"]["message"] == error["message"]
    assert groups[-1]["first"]["actual"] is None


def test_reference_values_need_more_than_a_shared_path():
    probe = dict(kind="probe_divergence", frame=6, path="Map:cells", where="[0]", expected=2, actual=3)
    cases = [dict(name=str(i), findings=[finding]) for i, finding in enumerate(
        [probe, dict(probe, where="[1]"), dict(probe, actual=9), dict(probe, frame=12)])]
    groups = group_findings(cases, {})
    assert [g["cases"] for g in groups] == [["0", "3"], ["1"], ["2"]]


def test_unique_text_edit_links_sparse_cases_to_richer_event_in_either_order():
    sparse = dict(name="late", findings=[mismatch(90, "HUD:text", "0 red 3s", "1 empty 3s")])
    full = dict(name="early", findings=[mismatch(12, "Player:score", 0, 1),
                                        mismatch(12, "HUD:text", "0 red 4s", "1 empty 4s")])
    for cases in ([sparse, full], [full, sparse]):
        group, = group_findings(cases, {})
        assert group["cases"] == [c["name"] for c in cases]
        assert group["count"] == 3 and group["first"]["path"] == "Player:score"
    other = dict(name="different", findings=[mismatch(12, "Other:points", 2, 4), full["findings"][1]])
    assert len(group_findings([sparse, full, other], {})) == 3


def test_distinct_limits_stay_separate_while_measurements_vary():
    cases = [dict(name=str(i), findings=[dict(mismatch(10, "Ball:speed", cap, value), op="le")])
             for i, (cap, value) in enumerate([(10, 12), (10, 14), (11, 12)])]
    assert [g["cases"] for g in group_findings(cases, {})] == [["0", "1"], ["2"]]


def diagnosis(cases, locations=None):
    """Summarize cases, checking the guarantees that hold for every report."""
    for case in cases:
        for f in case["findings"]:
            f.setdefault("severity", "error")
    groups = group_findings(cases, locations or {})
    before = deepcopy((cases, groups))
    report = consolidated_diagnosis(cases, groups)
    assert (cases, groups) == before and consolidated_diagnosis(cases, groups) == report
    assert json.loads(json.dumps(report, allow_nan=False)) == report
    header, *lines = report["text"].splitlines()
    assert [line.split()[0] for line in lines] == [g["id"] for g in groups]
    assert report["group_count"] == len(groups)
    assert report["finding_count"] == sum(g["count"] for g in groups)
    return report, header, lines


def press(t, action, pressed=True):
    return dict(t=t, action=action, pressed=pressed)


def test_diagnosis_of_clean_and_empty_reports():
    report, header, lines = diagnosis([dict(name="idle", findings=[]), dict(name="jump", findings=[])])
    assert report == dict(text=header, finding_count=0, group_count=0, affected_cases=[]) and not lines
    assert header.startswith("No findings in 2 cases")
    assert diagnosis([])[0]["affected_cases"] == []


def test_diagnosis_covers_simultaneous_symptoms_inputs_scope_and_leads():
    plan = dict(timeline=[press(0.1, "aim"), press(0.2, "throw"), press(0.5, "pause"), press(0.9, "later")],
                expect=[dict(at=0.5), dict(at=0.5), dict(at=0.5)])
    rows = [dict(mismatch(30, path, *values), index=i, guidance="Inspect writers.") for i, (path, *values) in
            enumerate([("Ring:hit", True, False), ("Score:value", 1, 0), ("Score:text", "1", "")])]
    cases = [dict(name="idle", findings=[]), dict(name="throw", findings=rows, replay=plan, physics_fps=60),
             dict(name="again", findings=deepcopy(rows[:2]), replay=plan)]
    site = dict(script="res://ring.gd", function="score", line=7, reason="possible writer on this node")
    handler = dict(script="res://level.gd", function="_input", line=3, action="throw")
    report, header, (line,) = diagnosis(cases, {("throw", 0): [site, handler]})
    assert header.startswith("5 findings in 2 of 3 cases, 1 likely distinct group.")
    assert report["affected_cases"] == ["throw", "again"]
    for part in ("g1 [error] expectation failed at Ring:hit (frame 30 of throw) | expected true, actual false.",
                 "Score:value (expected 1, actual 0)", 'Score:text (expected "1", actual "")',
                 "latest first | press throw at 0.2s, press aim at 0.1s.",
                 "Seen in 2 of 3 cases (throw, again), 5 findings.",
                 "Possible causes | res://ring.gd:7 score (possible writer on this node) | res://level.gd:3 _input"):
        assert part in line
    # An input on the sampled tick or later cannot have caused the sample.
    assert "pause" not in line and "later" not in line and "idle" not in line
    handler["action"] = "pause"
    assert "_input" not in diagnosis(cases, {("throw", 0): [handler]})[2][0]


def test_diagnosis_keeps_missing_null_and_ordered_expectations_apart():
    runs = [dict(ok=True, exit_code=0, ended_by="duration", frames=60, physics_fps=60, errors=[], warnings=[],
                 probes=[dict(frame=60, t=1.0, values={"Bag:item": value})]) for value in (0, None)]
    cases = [dict(name="null", findings=diagnose(runs[1], runs[0]), physics_fps=60, replay=dict(timeline=[press(1, "drop")])),
             dict(name="rules", findings=[dict(mismatch(6, "A:b", 0, None), reason="missing"),
                                          dict(mismatch(6, "A:c", 5, 0), op="ge"),
                                          dict(mismatch(6, "A:d", 5, "5"), reason="type")])]
    cases[1]["findings"] += [mismatch(6, "A:e", "same", "same"), mismatch(6, "A:f", "a\u2028b", "a b")]
    cases[1]["findings"][-1]["frame"] = 7
    _, _, lines = diagnosis(cases)
    assert "Bag:item (frame 60 of null) | expected 0, actual null. No input before it." in lines[0]
    assert "expected 0, actual no trustworthy sample. Inputs unknown." in lines[1]
    assert "expected >= 5, actual 0." in lines[2]
    assert 'expected 5, actual "5" (type).' in lines[3]
    assert 'actual "same" (difference trimmed from the report).' in lines[4]
    assert 'expected "a\\u2028b", actual "a b".' in lines[5]


def test_diagnosis_of_runtime_errors_does_not_invent_input_order():
    drive = "C:" + "/private/thing.gd"
    error = dict(kind="runtime_error", message=f"bad\ncall in {drive}", file="res://a.gd", line=8, frame=20,
                 count=3, guidance="Fix the first error first.")
    bad = dict(kind="invalid_run", message="invalid timeline", code="bad_argument", guidance="Correct the plan.")
    cases = [dict(name="use", findings=[error], replay=dict(timeline=[press(0.2, "use"), dict(t=1, key="A")])),
             dict(name="typo", findings=[bad], replay=dict(timeline=[None, dict(action="x"), dict(t="soon")]))]
    _, _, lines = diagnosis(cases)
    assert "runtime error at res://a.gd:8 (frame 20 of use) | bad call in <path>, count 3." in lines[0]
    assert "timing unknown) | press use at 0.2s, press key A at 1s." in lines[0]
    assert "Fix the first error first." in lines[0] and "private" not in lines[0]
    assert "invalid timeline, code bad_argument. No timed inputs in this case." in lines[1]


def test_diagnosis_bounds_details_but_lists_every_group():
    long = "x" * 300
    many = [mismatch(9, f"Node{i}:value", 0, i + 1) for i in range(20)]
    cases = [dict(name="many", findings=many, replay=dict(timeline=[press(i / 100, f"a{i}") for i in range(50)])),
             dict(name="text", findings=[mismatch(9, "Log:text", long + "old", long + "new")])]
    cases += [dict(name=f"case-{i}", findings=[mismatch(9, f"Other{i}:value", 0, 1)]) for i in range(30)]
    report, _, lines = diagnosis(cases)
    assert len(lines) == 32 and len(report["affected_cases"]) == 32
    assert "Node12:value, +7 more." in lines[0] and "a4 " not in lines[0].partition("unknown) | ")[2]
    assert "xold" in lines[1] and "xnew" in lines[1]
    assert all(f"Other{i}:value" in lines[i + 2] for i in range(30))
    assert max(map(len, lines)) < 1500
