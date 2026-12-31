"""Tier-0 differential dispatch and independent history checks."""

from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_gates as gates
import rah_reference as reference


class Tier0ReferenceTests(unittest.TestCase):
    def setUp(self):
        self.data = reference.load_cases()
        self.cases = {c["id"]: c for c in self.data["cases"] if c.get("tier0")}

    def test_stock_handlers_receive_original_values_and_explicit_targets(self):
        self.assertGreaterEqual(len(self.cases), 10)
        for case in self.cases.values():
            with self.subTest(case=case["id"]):
                plan = reference.reference_steps(self.data, case)
                step = plan["steps"][2]
                self.assertEqual(step, {"op": case["operation"], "arguments": case["arguments"]})
                self.assertNotIn("save", step["arguments"])
                self.assertEqual([s["label"] for s in plan["steps"] if s["op"] == "save"],
                                 ["op", "undo", "redo"] if case["undo_redo"] else ["op"])
                self.assertEqual(plan["save_scene"], case["operation"] == "set_property"
                                 or case["arguments"].get("sub_resource") is not None)

    def test_external_resource_history_is_compared_instead_of_empty_scene_history(self):
        case = self.cases["resource-script-edit"]
        stock = {"actions": ["Set title"], "position": 0, "unsaved": True}
        golden = {"driver": {"steps": [{"op": "save", "label": "op", "history": stock}]}}
        actual = {"actions": [], "position": -1, "unsaved": False, "global": dict(stock, unsaved=False)}
        rules = gates.rah_diff.load_expected_differences(known_ids=gates.DIFFERENTIAL_DECISIONS)
        self.assertFalse(gates.differential_history(case, "op", golden, actual, []).ok)
        self.assertTrue(gates.differential_history(case, "op", golden, actual, rules).ok)
        actual["global"]["actions"] = []
        self.assertFalse(gates.differential_history(case, "op", golden, actual, rules).ok)

    def test_scene_subresource_uses_scene_history_and_scene_save(self):
        case = self.cases["resource-scene-sub-edit"]
        plan = reference.reference_steps(self.data, case)
        self.assertTrue(plan["save_scene"])
        self.assertFalse(plan["resource_history"])
        state = {"actions": ["Set title"], "position": 0, "unsaved": False}
        golden = {"driver": {"steps": [{"op": "save", "label": "op", "history": state}]}}
        self.assertTrue(gates.differential_history(case, "op", golden, {**state, "global": {}}, []).ok)


if __name__ == "__main__":
    unittest.main()
