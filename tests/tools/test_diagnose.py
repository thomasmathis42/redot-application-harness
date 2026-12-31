"""Structured diagnosis of recorded runs. No player is launched."""
import copy
import json
from pathlib import Path
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_diagnose  # noqa: E402
from rah_diagnose import diagnose  # noqa: E402
from rah_run import decode, failure  # noqa: E402


def run(samples=None, **fields):
    samples = {30: {"Hero:x": 1.0}, 60: {"Hero:x": 2.0}} if samples is None else samples
    probes = [{"frame": frame, "t": frame / 60, "values": values} for frame, values in samples.items()]
    return {"ok": True, "exit_code": 0, "fps": 60, "physics_fps": 60, "frames": 60, "seconds": 1, "ended_by": "duration",
            "errors": [], "warnings": [], "calls": [], "probes": probes, **fields}


def pick(findings, kind):
    assert all(isinstance(item["kind"], str) and item["severity"] in ("error", "warning")
               and isinstance(item["guidance"], str) and item["guidance"] for item in findings)
    json.dumps(findings, allow_nan=False)
    return [item for item in findings if item["kind"] == kind]


def only(findings, kind):
    found = pick(findings, kind)
    assert len(found) == 1 and len(findings) == 1, findings
    return found[0]


def test_clean_run_and_equal_reference_have_no_findings():
    assert diagnose(run()) == [] and diagnose(run(), run()) == []


def test_errors_locate_the_script_and_merge_repeats():
    row = {"message": "Invalid access", "file": None, "line": 812, "frame": 7,
           "stack": [{"file": "res://hero.gd", "line": 12, "function": "_tick"}]}
    later = dict(row, frame=8)
    item = only(diagnose(run(ok=False, errors=[row, later], console_errors=["SCRIPT ERROR: Invalid access"])), "runtime_error")
    assert (item["file"], item["line"], item["frame"], item["count"]) == ("res://hero.gd", 12, 7, 2)
    item = only(diagnose(run(ok=False, errors=[dict(row, stack=[])])), "runtime_error")
    assert "file" not in item and "line" not in item  # Line 812 belongs to engine source.
    item = only(diagnose(run(ok=False, console_errors=["ERROR: leaked at exit"])), "runtime_error")
    assert item["message"] == "leaked at exit"


def test_warnings_and_failed_calls():
    warning = {"message": "slow", "file": "res://a.gd", "line": 3, "stack": [], "frame": 1}
    item = only(diagnose(run(warnings=[warning], console_warnings=["WARNING: slow"])), "runtime_warning")
    assert item["severity"] == "warning" and item["line"] == 3
    item = only(diagnose(run(calls=[{"t": 0, "frame": 0, "tool": "spawn", "error": {"message": "no slot"}}])), "call_error")
    assert item["tool"] == "spawn" and item["message"] == "no slot"


@pytest.mark.parametrize("fields, kind, severity", [
    ({"ended_by": "exited"}, "early_exit", "error"), ({"ended_by": None}, "early_exit", "error"),
    ({"ended_by": "until"}, "early_exit", "warning"), ({"exit_code": 3}, "exit_code", "error"),
    ({"exit_code": False}, "exit_code", "error"), ({"truncated": True}, "truncated", "error"),
    ({"encoder_truncated": True}, "truncated", "error"), ({"ok": False}, "invalid_run", "error"),
    ({"ok": 1}, "invalid_run", "error"), ({"frames": True}, "invalid_data", "error"),
    ({"errors": None}, "invalid_data", "error"), ({"warnings": [1]}, "invalid_data", "error"),
    ({"probes": None}, "invalid_data", "error"), ({"physics_fps": 0}, "invalid_data", "error"),
])
def test_unhealthy_runs(fields, kind, severity):
    assert only(diagnose(run(**fields)), kind)["severity"] == severity


def test_runner_failures_and_partial_runs():
    assert only(diagnose(failure("timeout", "too slow")), "timeout")["code"] == "timeout"
    assert only(diagnose(failure("io", "bad disk")), "invalid_run")["code"] == "io"
    assert only(diagnose(None), "invalid_run")
    assert only(diagnose(decode(b"", b"record ", 5, 60)), "invalid_run")["exit_code"] == 5
    invalid = {"__rah_error": True, "message": "invalid probe: Hero:y", "details": {"code": "bad_argument"}}
    stream = b"record " + json.dumps(["invalid", invalid]).encode()
    item = only(diagnose(decode(stream, b"record ", 1, 60)), "invalid_run")
    assert item["code"] == "bad_argument" and item["message"].endswith("Hero:y")
    invalid["details"].update(argument="probes[0]", guidance="Check the node name.")
    item = only(diagnose({"ok": False, "error": invalid}), "invalid_run")
    assert item["argument"] == "probes[0]" and item["guidance"] == "Check the node name."
    assert pick(diagnose(failure("timeout", "too slow"), run()), "comparison_skipped")


@pytest.mark.parametrize("change", [{"frame": True}, {"frame": 61}, {"frame": 60}, {"frame": 10 ** 400}, {"t": 0.7}, {"t": float("nan")}, {"t": None}, {"values": []}])
def test_malformed_probes_are_not_compared(change):
    bad = run()
    bad["probes"][0].update(change)
    findings = diagnose(bad, run())
    assert pick(findings, "invalid_data")[0]["fields"] == ["probes"] and pick(findings, "comparison_skipped")
    assert only(diagnose(run(), bad), "bad_reference")


def test_first_divergence_for_each_path():
    good = run({f: {"A": 0, "B": 0} for f in (20, 40, 60)})
    bad = run({20: {"A": 0, "B": 0}, 40: {"A": 5, "B": 0}, 60: {"A": 9, "B": 1}})
    bad["probes"].reverse()
    found = pick(diagnose(bad, good), "probe_divergence")
    assert [(f["path"], f["frame"], f["expected"], f["actual"]) for f in found] == [("A", 40, 0, 5), ("B", 60, 0, 1)]
    assert found[0]["t"] == 40 / 60


@pytest.mark.parametrize("expected, actual, same", [
    (1, 1.0, True), (100000.0, 100000.4, True), (0.0, 0.6, False), (True, 1, False), (0, False, False), (True, True, True),
    (None, 0, False), ("1", 1, False), ("a", "a", True), ([1, 2], [1, 2.1], True), ([1], [1, 2], False),
    ({"a": 1}, {"b": 1}, False), (10 ** 400, 1.5, False), (float("nan"), float("nan"), False),
    ({"type": "Vector2", "text": "Vector2(1, 2)"}, {"type": "Vector2", "text": "Vector2(1.4, 2e0)"}, True),
    ({"type": "Vector2", "text": "Vector2(1, 2)"}, {"type": "Vector2", "text": "Vector2(1, 3)"}, False),
    ({"type": "Vector2", "text": "Vector2(1, 2)"}, {"type": "Vector2", "text": "Vector2(1, nan)"}, False),
    ({"type": "NodePath", "text": 'NodePath("1.1")'}, {"type": "NodePath", "text": 'NodePath("1.2")'}, False),
])
def test_values_use_absolute_tolerance(expected, actual, same):
    findings = diagnose(run({60: {"v": actual}}), run({60: {"v": expected}}), 0.5)
    assert bool(pick(findings, "probe_divergence")) is not same


def test_nested_difference_names_the_part():
    item = only(diagnose(run({60: {"v": {"hp": [1, 2]}}}), run({60: {"v": {"hp": [1, 3]}}})), "probe_divergence")
    assert (item["where"], item["expected"], item["actual"]) == ('["hp"][1]', 3, 2)


def test_missing_and_unexpected_samples_fail():
    item = only(diagnose(run({60: {"Hero:x": 2.0}}), run()), "probe_missing")
    assert item["frame"] == 30 and item["path"] == "Hero:x" and item["count"] == 1 and item["severity"] == "error"
    assert only(diagnose(run(), run({60: {"Hero:x": 2.0}})), "probe_unexpected")["frame"] == 30
    assert only(diagnose(run({}), run()), "probe_missing")["count"] == 2


@pytest.mark.parametrize("reference", [{}, [], False, run({}), run({60: {}}), run(ok=False), run(ended_by="exited"),
                                       run(truncated=True), failure("timeout", "slow")])
def test_bad_reference_fails_closed(reference):
    assert only(diagnose(run(), reference), "bad_reference")["severity"] == "error"


def test_different_clock_is_not_compared():
    assert only(diagnose(run(), run(fps=30)), "reference_mismatch")["fields"] == ["fps"]


def test_cut_and_non_finite_values():
    cut = run({60: {"v": {"type": "PackedByteArray", "size": 999, "truncated": True}}})
    assert only(diagnose(cut), "truncated_probe")["severity"] == "warning"
    assert pick(diagnose(cut, cut), "probe_incomparable")[0]["severity"] == "error"
    for value in ({"type": "float", "text": "-inf"}, {"type": "Vector2", "text": "Vector2(nan, 0)"}):
        assert only(diagnose(run({60: {"v": value}})), "non_finite_probe")["path"] == "v"


@pytest.mark.parametrize("path", [
    "Q:" + r"\Some Folder\it's (new)\secret.gd", "Q:" + "/some folder/secret.gd",
    r"\\server\share\secret", "//server/share/secret", "/" + "home/person/secret",
    "at:/mnt/disk/secret", "file://" + "/" + "home/person/secret", "/" + "q/work/secret"])
def test_machine_paths_are_redacted(path):
    error = {"message": "Cannot open " + path, "file": path, "line": 4, "stack": [{"file": path, "line": 5}], "frame": 1}
    result = run({60: {"v": path, "list": [path], path: 1}}, ok=False, errors=[error], console_errors=["ERROR: Bad " + path])
    good = run({60: {"v": "ok", "list": ["ok"], path: 2}})
    for findings in (diagnose(result, good), diagnose(failure("bad_argument", "bad " + path))):
        text = json.dumps(findings)
        assert "secret" not in text and "person" not in text and "<path>" in text


def test_project_and_node_paths_are_kept():
    message = "Missing res://art/hero.png at /root/Main/Hero, see https://example.org/one/two"
    assert only(diagnose(run(ok=False, console_errors=["ERROR: " + message])), "runtime_error")["message"] == message


def test_noise_is_capped_without_hiding_other_faults():
    noise = ["ERROR: " + str(n) + "x" * 9000 for n in range(500)]
    findings = diagnose(run({60: {"v": 1}}, ok=False, console_errors=noise), run({60: {"v": 2}}))
    errors = pick(findings, "runtime_error")
    assert len(errors) == rah_diagnose.MAX_PER_KIND and all(len(f["message"]) <= rah_diagnose.MAX_TEXT for f in errors)
    assert pick(findings, "findings_omitted")[0]["count"] == 500 - len(errors)
    assert pick(findings, "probe_divergence")


def test_inputs_are_unchanged_and_tolerance_is_validated():
    result, reference = run(), run({60: {"Hero:x": 7}})
    before = copy.deepcopy((result, reference))
    diagnose(result, reference)
    assert (result, reference) == before
    for bad in (True, -1, float("nan"), float("inf"), "1", None):
        with pytest.raises(ValueError):
            diagnose(run(), run(), bad)
