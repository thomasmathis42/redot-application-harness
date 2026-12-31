"""Detailed reports must keep the check's verdict and show only recorded evidence."""

from copy import deepcopy
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from rah_causes import probable_causes  # noqa: E402
from rah_depth import MAX_SOURCE_LINES, deep  # noqa: E402
from rah_groups import group_findings  # noqa: E402

SITE = dict(script="res://tram.gd", line=22, function="board", reason="possible writer on this node")


def report(*cases, compared=False, sites=None, **extra):
    groups = group_findings(cases, sites or {})
    counts = {key: sum(c["verification"] == key for c in cases)
              for key in ("verified", "mismatch", "inconclusive", "unchecked")}
    errors = counts["mismatch"] + counts["inconclusive"]
    return dict(ok=not errors, compared=compared, error_cases=errors, tolerance=1e-5,
                verification=counts, cases=list(cases), case_count=len(cases), groups=groups,
                diagnosis=dict(causes=probable_causes(cases, groups)), **extra)


def played(name, rows, timeline=()):
    """Build a 10 Hz case from (frame, path, expected, actual) rows."""
    rules, results, findings = [], [], []
    for index, (frame, path, expected, actual) in enumerate(rows):
        status = "pass" if expected == actual else "mismatch"
        rules.append(dict(at=frame / 10, path=path, op="eq", value=expected))
        results.append(dict(frame=frame, status=status, actual=actual))
        if status == "mismatch":
            findings.append(dict(kind="expectation_failed", severity="error", index=index, path=path, frame=frame,
                                 op="eq", expected=expected, actual=actual, reason=status))
    return dict(name=name, verification="mismatch" if findings else "verified", physics_fps=10,
                replay=dict(timeline=list(timeline), expect=rules), findings=findings,
                expectation_count=len(rules), expectation_results=results, expectation_failures=len(findings))


def ride():
    return played("ride", [
        (0, "Tram:rider", -1, -1), (0, "Lamp:lit", True, True), (0, "Clock:ticks", 100, 100),
        (3, "Tram:rail", 54, 54), (3, "Tram:rider", -1, -1),
        (4, "Lamp:lit", True, True), (4, "Clock:ticks", 96, 96), (4, "Tram:rail", 56, 56),
        (4, "Tram:rider", 0, -1), (6, "Tram:rail", 60, 60),
    ], [dict(tick=1, action="east"), dict(t=0.2, action="bell"), dict(t=0.3, action="bell", pressed=False),
        dict(t=0.4, action="late")])


def line_with(text, start):
    return next(row for row in text.splitlines() if row.startswith(start))


def test_deep_keeps_all_leads():
    cases = [played(f"plan-{i}", [(4, f"Node{i}:count", 1, 2)]) for i in range(17)]
    data = report(*cases)
    assert "Node16:count" in deep(data)


def test_deep_states_partial_coverage_and_repairs():
    clean = played("press", [(2, "Flag:set", True, True)])
    partial = deep(report(clean, not_rerun=["hold"], catalog_truncated=True, coverage=dict(deferred=["a", "b"])))
    assert "Partial retest" in partial and "Discovery catalog truncated" in partial
    assert "**Deferred follow-ups** 2" in partial and "1 not rerun" in partial
    repair = dict(verified=False, fixed=["press"], remaining=[], regressions=[], untested=["hold"],
                  inconclusive=[], evidence=[])
    fixed = deep(report(clean, repair=repair))
    assert "Repair not verified" in fixed and "1 fixed" in fixed and "1 untested" in fixed


def test_deep_labels_warnings_and_runtime_messages():
    issue = dict(kind="paused_input", severity="warning", frame=20, t=2, path="Panel:text",
                 expected="Ready", actual="Done")
    row = deep(report(dict(name="tap", verification="unchecked", physics_fps=10, replay={}, findings=[issue])))
    assert 'paused input (warning)' in row and 'control "Ready", actual "Done"' in row
    crash = dict(kind="runtime_error", severity="error", message="missing node")
    row = deep(report(dict(name="boot", verification="inconclusive", replay={}, findings=[crash])))
    assert "Inconclusive" in row and "runtime error (error)" in row and "missing node" in row


def test_deep_shows_passing_state_earlier_samples_and_inputs_before_the_frame():
    data = report(ride(), sites={("ride", 0): [SITE]})
    original = deepcopy(data)
    text = deep(data)
    assert data == original
    assert "**Verdict** Mismatch found." in text and "## c1 (g1)" in text
    states = line_with(text, "- **Passes at frame 4**")
    # The same node leads, then changed state, then state that never changed.
    assert states.index("Tram:rail = 56") < states.index("Clock:ticks = 96") < states.index("Lamp:lit = true")
    assert "60" not in states and "54" not in states
    earlier = line_with(text, "- **Earlier samples**")
    assert earlier.index("-1 at frame 0` (pass)") < earlier.index("-1 at frame 3` (pass)")
    history = line_with(text, "- **Input history** (10 Hz)")
    assert "`tick 1 press east`, `tick 2 press bell`, `tick 3 release bell`" in history and "late" not in text
    assert line_with(text, "- **Still down at frame 4**").endswith("`east`.")
    assert "`g1`" in text and "res://tram.gd:22 board" in text
    assert "## Limitations" in text and "Source context was not supplied" in text
    assert "Recent inputs" not in text and "Same frame" not in text


def test_deep_links_later_state_to_display_change():
    data = report(played("energy", [(2, "Board:text", "Power 90", "Power 30"),
                                    (4, "Tram:charge", 90, 30), (4, "Board:text", "Power 90", "Power 30")]))
    row = line_with(deep(data), "- **Related state at other frames**")
    assert "frame 4" in row and "Tram:charge" in row and "expected 90, actual 30" in row


def test_deep_links_simultaneous_mismatches_to_their_cause():
    case = played("lift", [(4, "Tram:deck", 0, 1), (4, "Tram:height", 190.0, 380.0)])
    text = deep(report(case))
    row = line_with(text, "- **Also differs at frame 4**")
    assert "Tram:height" in row and "expected 190.0, actual 380.0" in row and row.endswith("(c1).")
    assert "no other passing rule" in text and "no prior input" in text
    assert line_with(text, "- **Earlier samples**").endswith("none.")
    assert "**Possible writers** none located" in text


def test_deep_does_not_order_inputs_against_an_untimed_finding():
    crash = dict(kind="runtime_error", severity="error", message="missing node")
    case = dict(name="boot", verification="inconclusive", physics_fps=10, findings=[crash],
                replay=dict(timeline=[dict(t=0.2, action="east"), "broken", dict(t="soon", action="west")]))
    text = deep(report(case))
    assert "- **Case inputs** (10 Hz) `tick 2 press east`." in text and "is unknown" in text
    assert "Still down" not in text and "Passes at" not in text and "west" not in text


def test_missing_sample_does_not_claim_scheduled_inputs_ran():
    case = played("quit", [(4, "Tram:deck", 0, None)], [dict(tick=2, action="east")])
    case["findings"][0]["reason"] = "missing"
    case["expectation_results"][0] = dict(frame=4, status="missing")
    case["verification"] = "inconclusive"
    text = deep(report(case))
    assert "Scheduled inputs may not have run" in text and "Still down" not in text


def test_held_contacts_and_controllers_are_independent():
    timeline = [dict(tick=0, touch=1), dict(tick=1, joy_button=2, device=1),
                dict(tick=2, joy_button=2, device=2), dict(tick=3, joy_button=2, device=2, pressed=False)]
    text = deep(report(played("pad", [(4, "Tram:deck", 0, 1)], timeline)))
    held = line_with(text, "- **Still down")
    assert "touch 1" in held and "joy button 2 on device 1" in held and "device 2" not in held


def test_long_history_keeps_the_latest_inputs():
    timeline = [dict(tick=i, action="tap", pressed=not i % 2) for i in range(30)]
    text = deep(report(played("mash", [(40, "Tram:deck", 0, 1)], timeline)))
    row = line_with(text, "- **Input history**")
    assert "(+18 earlier)" in row and "tick 29 release tap" in row and "tick 17 " not in row


def test_source_context_is_quoted_once_bounded_and_escaped():
    first, second = played("a", [(4, "Tram:rider", 0, -1)]), played("b", [(5, "Tram:deck", 1, 0)])
    data = report(first, second, sites={("a", 0): [SITE], ("b", 0): [SITE, dict(SITE, line=40)]})
    rows = ["21: \tif near(stop):", "22: ```", "## fake\n## heading\u202e"]
    rows += [f"{i}: pass" for i in range(23, 23 + MAX_SOURCE_LINES)]
    text = deep(data, {(SITE["script"], SITE["line"]): rows})
    lines = text.splitlines()
    assert lines.count("````text") == lines.count("````") == 1
    assert "if near(stop):" in text and "\n## heading" not in text and "\u202e" not in text
    assert "3 more context lines omitted." in text
    assert text.count("Source near") == 1 and "source under c1" in text and "source unavailable" in text
    assert "Source excerpts are partial" in text and "not supplied" not in text


def test_game_text_cannot_escape_into_other_blocks():
    payload = "x`\n## fake\n```\n[link](target)\u202e"
    case = played(payload, [(2, payload, 1, 1), (4, payload, payload, 0), (4, "Other:value", payload, payload)],
                  [dict(t=0.1, action=payload)])
    text = deep(report(case))
    assert "\n## fake" not in text and "```" not in text and "\u202e" not in text
    assert all(row.count("`") % 2 == 0 for row in text.splitlines())


def test_clean_deep_report_keeps_scope_without_inventing_causes():
    text = deep(report(played("press", [(2, "Flag:set", True, True)]), not_rerun=["hold"]))
    assert "Partial retest" in text and "No findings" in text and "not rerun" in text
    assert "## c1" not in text and "Causes," not in text and "Source" not in text
