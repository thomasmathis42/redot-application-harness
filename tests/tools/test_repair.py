"""Compare saved checker reports without starting a player."""

from copy import deepcopy
import json
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from rah_repair import repair_report  # noqa: E402


def case(name, *values):
    rules = [dict(path="Meter:value", at=i, op="eq", value=i) for i in range(len(values))]
    results = [dict(frame=60 * i, status="pass" if v == i else "mismatch", actual=v)
               for i, v in enumerate(values)]
    issues = [dict(kind="expectation_failed", severity="error", index=i)
              for i, result in enumerate(results) if result["status"] == "mismatch"]
    row = dict(name=name, findings=issues, verification="mismatch" if issues else "verified",
               expectation_count=len(rules), expectation_failures=len(issues), expectation_results=results)
    row["replay" if issues else "inputs"] = {"expect": rules}
    return row


def report(*cases):
    counts = {v: sum(c["verification"] == v for c in cases)
              for v in ("verified", "mismatch", "unchecked", "inconclusive")}
    return dict(ok=counts["verified"] == len(cases), compared=False, tolerance=1e-5,
                case_count=len(cases), cases=list(cases), verification=counts, error_cases=counts["mismatch"])


class RepairTests(unittest.TestCase):
    def test_verified_with_matching_evidence_in_original_case_order(self):
        before = report(case("a", 0, 4), case("b", 0))
        after = report(case("b", 0), case("a", 0, 1))
        saved = deepcopy((before, after))
        result = repair_report(before, after)
        self.assertTrue(result["verified"])
        self.assertEqual(result["fixed"], ["a"])
        self.assertEqual(result["evidence"], [dict(
            case="a", index=1, path="Meter:value", at=1, op="eq", expected=1,
            before=dict(frame=60, status="mismatch", actual=4),
            after=dict(frame=60, status="pass", actual=1))])
        self.assertIn("Meter:value", result["text"])
        self.assertIn("60", result["text"])
        self.assertEqual(json.loads(json.dumps(result)), result)
        self.assertEqual((before, after), saved)

    def test_remaining_and_regressed_cases_ignore_group_ids(self):
        before = report(case("a", 1), case("b", 2), case("c", 0, 1))
        after = report(case("c", 0, 3), case("a", 0), case("b", 4))
        before["groups"] = [dict(id="g1", cases=["a", "b"])]
        after["groups"] = [dict(id="g1", cases=["c"])]
        result = repair_report(before, after)
        self.assertFalse(result["verified"])
        self.assertEqual(result["fixed"], ["a"])
        self.assertEqual(result["remaining"], ["b"])
        self.assertEqual(result["regressions"], ["c"])
        self.assertEqual([(e["case"], e["before"]["actual"], e["after"]["actual"])
                          for e in result["evidence"]], [("a", 1, 0), ("b", 2, 4), ("c", 1, 3)])

    def test_partial_retest_preserves_omitted_failures_and_controls(self):
        before = report(case("a", 1), case("b", 2), case("c", 0))
        after = report(case("a", 0))
        result = repair_report(before, after)
        self.assertFalse(result["verified"])
        self.assertEqual(result["fixed"], ["a"])
        self.assertEqual(result["untested"], ["b", "c"])
        self.assertIsNone(result["evidence"][1]["after"])

    def test_remaining_case_shows_a_shift_to_another_rule(self):
        result = repair_report(report(case("a", 2, 1)), report(case("a", 0, 3)))
        self.assertEqual(result["remaining"], ["a"])
        self.assertEqual(result["fixed"], [])
        self.assertEqual([e["index"] for e in result["evidence"]], [0, 1])

    def test_null_sample_is_evidence_but_missing_sample_is_not(self):
        old, new = case("a", 1), case("a", 0)
        old["replay"]["expect"][0]["value"] = new["inputs"]["expect"][0]["value"] = None
        new["expectation_results"][0]["actual"] = None
        result = repair_report(report(old), report(new))
        self.assertTrue(result["verified"])
        self.assertIsNone(result["evidence"][0]["after"]["actual"])
        new["expectation_results"] = [dict(frame=0, status="missing")]
        new["verification"] = "inconclusive"
        result = repair_report(report(old), report(new))
        self.assertEqual(result["inconclusive"], ["a"])
        self.assertNotIn("actual", result["evidence"][0]["after"])
        self.assertFalse(result["verified"])

    def test_incomplete_or_incompatible_evidence_never_credits_a_fix(self):
        before = report(case("a", 1, 2))
        for change in (
            lambda c: c.update(verification="unchecked"),
            lambda c: c.update(verification="inconclusive"),
            lambda c: c.update(expectation_count=1),
            lambda c: c["expectation_results"].pop(),
            lambda c: c["expectation_results"][0].pop("actual"),
            lambda c: c["expectation_results"][0].update(status="missing"),
            lambda c: c["expectation_results"][0].update(frame=1),
            lambda c: c["inputs"]["expect"][0].update(value=False),
            lambda c: c["inputs"]["expect"].reverse(),
            lambda c: c["inputs"].pop("expect"),
        ):
            row = case("a", 0, 1)
            change(row)
            with self.subTest(row=row):
                result = repair_report(before, report(row))
                self.assertFalse(result["verified"])
                self.assertEqual(result["fixed"], [])
                self.assertEqual(result["inconclusive"], ["a"])

    def test_no_success_from_an_incomplete_or_unclean_run(self):
        before = report(case("a", 1))
        clean = report(case("a", 0))
        for after in (report(), report(case("a", 0), case("a", 0)), report(case("a", 0), case("b", 0)),
                      dict(clean, ok=False), dict(clean, compared=True), dict(clean, tolerance=1),
                      dict(clean, case_count=2), dict(clean, not_rerun=["b"]),
                      dict(clean, verification=dict(clean["verification"], unchecked=1))):
            with self.subTest(after=after):
                self.assertFalse(repair_report(before, after)["verified"])
        before["cases"][0]["verification"] = "inconclusive"
        result = repair_report(before, clean)
        self.assertFalse(result["verified"])
        self.assertEqual(result["fixed"], [])
