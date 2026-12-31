"""Submission text must preserve the check's scope and the limits of its evidence."""

from copy import deepcopy
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from rah_causes import probable_causes  # noqa: E402
from rah_groups import group_findings  # noqa: E402
from rah_repair import repair_report  # noqa: E402
from rah_submission import submission  # noqa: E402


def report(*cases, compared=False, sites=None, **extra):
    groups = group_findings(cases, sites or {})
    counts = {key: sum(c["verification"] == key for c in cases)
              for key in ("verified", "mismatch", "inconclusive", "unchecked")}
    errors = counts["mismatch"] + counts["inconclusive"]
    return dict(ok=not errors, compared=compared, error_cases=errors, tolerance=1e-5,
                verification=counts, cases=cases, case_count=len(cases), groups=groups,
                diagnosis=dict(causes=probable_causes(cases, groups)), **extra)


def checked(name, actual):
    rule = dict(path="Flag:value", at=0.5, op="eq", value=1)
    issues = [] if actual == 1 else [dict(kind="expectation_failed", severity="error", frame=15, index=0,
                                        path=rule["path"], op="eq", expected=1, actual=actual, reason="mismatch")]
    return dict(name=name, verification="mismatch" if issues else "verified", physics_fps=30,
                replay=dict(expect=[rule]), expectation_count=1, expectation_failures=len(issues),
                expectation_results=[dict(frame=15, status="mismatch" if issues else "pass", actual=actual)],
                findings=issues)


def test_reference_evidence_and_sites_use_only_inputs_before_the_sample():
    issue = dict(kind="probe_divergence", severity="error", frame=10, t=0.5,
                 path="Counter:value", expected=2, actual=3)
    case = dict(name="tap", verification="mismatch", physics_fps=20,
                replay=dict(timeline=[dict(tick=3, action="take"), dict(t=0.25, action="take", pressed=False),
                                      dict(t=0.49, action="late")]),
                findings=[issue, dict(issue, path="Flag:set", expected=False, actual=True)])
    site = dict(script="res://counter.gd", line=7, function="collect")
    data = report(case, compared=True, sites={("tap", 0): [site]})
    original = deepcopy(data)
    text = submission(data)
    assert data == original
    assert text.startswith("# Gameplay QA") and "Reference comparison" in text and "1 mismatch" in text
    assert text.count("## ") == 1 and "c1 (g1)" in text and "tap" in text and "frame 10" in text
    assert "press take at 3 for 2 ticks" in text and "20 Hz" in text and "late" not in text
    assert "Counter:value" in text and "expected 2, actual 3" in text and "expected false, actual true" in text
    assert "unconfirmed" in text and "Possible writers" in text and "res://counter.gd:7 collect" in text
    assert "res://" not in text.split("Possible writers")[0]


def test_clean_diagnostics_reference_and_partial_retest_are_distinct():
    idle = dict(name="idle", verification="unchecked", findings=[])
    diagnostic = submission(report(idle))
    assert "Diagnostic only" in diagnostic and "1 unchecked" in diagnostic and "No findings" in diagnostic
    reference = submission(report(idle, compared=True))
    assert "No differences" in reference and "1 unchecked" in reference and "no explicit rules" in reference
    mixed = submission(report(idle, checked("press", 1), not_rerun=["hold"], catalog_truncated=True,
                              coverage=dict(deferred=["extra"])))
    assert "Partial retest" in mixed and "1 verified" in mixed and "1 unchecked" in mixed
    for compared in (True, False):
        text = submission(report(checked("passed", 1), compared=compared, not_rerun=["failed"]))
        assert "**Verdict** Partial retest" in text and "1 not rerun" in text
    assert "1 not rerun" in mixed and "hold" in mixed and "truncated" in mixed and "Deferred" in mixed


def test_linked_groups_share_one_entry_and_keep_the_representative_frame():
    issue = dict(kind="probe_divergence", severity="error", frame=20, t=1,
                 path="Panel:text", expected="Time 6", actual="Time 5")
    case = dict(name="wait", verification="mismatch", physics_fps=20, replay={},
                findings=[issue, dict(issue, path="Clock:value", frame=10, t=0.5, expected=6, actual=5)])
    text = submission(report(case, compared=True))
    assert text.count("## ") == 1 and "c1 (g1, g2)" in text
    assert "frame 10" in text and "Clock:value" in text and "expected 6, actual 5" in text


def test_control_difference_is_a_warning_without_a_gameplay_rule():
    issue = dict(kind="paused_input", severity="warning", frame=20, t=1, control="wait",
                 path="Panel:text", expected="Ready", actual="Done")
    case = dict(name="tap", verification="unchecked", physics_fps=20, replay={}, findings=[issue])
    text = submission(report(case))
    assert "Diagnostic only" in text and "(warning)" in text and 'control "Ready", actual "Done"' in text
    assert "expected" not in text


def test_missing_sample_and_truncation_do_not_become_mismatches():
    case = checked("press", 0)
    case.update(verification="inconclusive", expectation_results=[dict(frame=15, status="missing")])
    case["findings"][0].update(reason="missing", actual=None)
    case["findings"].append(dict(kind="truncated", severity="error", fields=["encoder_truncated"]))
    text = submission(report(case))
    assert "Inconclusive" in text and "no trustworthy sample" in text and "actual null" not in text
    assert "encoder_truncated" in text and "frame unknown" in text and text.count("## ") == 2


def test_markdown_from_game_text_cannot_escape_into_other_blocks():
    payload = "x`\n## fake\n```\n[link](target)\u202e"
    case = checked(payload, 0)
    case["findings"][0].update(path=payload, expected=payload)
    case["replay"]["timeline"] = [dict(t=0.1, action=payload)]
    text = submission(report(case))
    assert text.count("\n## ") == 1 and "```" not in text and "\u202e" not in text
    assert all(line.count("`") % 2 == 0 for line in text.splitlines())


def test_repair_needs_a_complete_recheck_even_if_replayed_cases_pass():
    before = report(checked("press", 0), checked("idle", 1))
    after = report(checked("press", 1), not_rerun=["idle"])
    after["repair"] = repair_report(before, after)
    text = submission(after)
    assert "Repair not verified" in text and "1 fixed" in text and "1 untested" in text
    assert "0 at frame 15" in text and "1 at frame 15" in text
    after = report(checked("press", 1), checked("idle", 1))
    after["repair"] = repair_report(before, after)
    assert "Repair verified" in submission(after)
