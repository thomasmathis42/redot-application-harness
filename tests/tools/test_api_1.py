"""Fault injection for the frozen add-on API checked by the default api gate."""

import json
from pathlib import Path
import sys
import unittest

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "tools"))
from gates.core import api_1_problems


class FrozenBindings(unittest.TestCase):
    def setUp(self):
        data = json.loads((REPO / "tests/fixtures/api_1/bindings.json").read_text(encoding="utf-8"))
        self.classes = {c["name"]: c for c in data}

    def test_all_original_bindings_are_required(self):
        self.assertEqual(set(self.classes), {"RAHRegistry", "RAHGameRegistry", "RAHCallContext"})
        self.assertEqual(sum(len(c["methods"]) for c in self.classes.values()), 14)
        for name, cls in self.classes.items():
            for kind in ("methods", "signals"):
                for member in cls.get(kind, []):
                    with self.subTest(name=name, member=member["name"]):
                        broken = dict(cls, **{kind: [m for m in cls[kind] if m != member]})
                        problems = api_1_problems({**self.classes, name: broken})
                        self.assertEqual(len(problems), 1)
                        self.assertIn(name + "." + member["name"], problems[0])

    def test_changed_arguments_and_defaults_fail_even_with_same_hash(self):
        methods = self.classes["RAHRegistry"]["methods"]
        register = next(m for m in methods if m["name"] == "register_tool")
        register["arguments"].reverse()
        error = next(m for m in methods if m["name"] == "make_error")
        del error["arguments"][1]["default_value"]
        self.assertEqual(len(api_1_problems(self.classes)), 2)

    def test_new_names_and_declaration_order_do_not_break_old_clients(self):
        methods = self.classes["RAHRegistry"]["methods"]
        methods.reverse()
        methods.append({"name": "future_method"})
        self.assertEqual(api_1_problems(self.classes), [])
        self.classes["RAHGameRegistry"]["inherits"] = "Node"
        del self.classes["RAHCallContext"]
        self.assertEqual(len(api_1_problems(self.classes)), 2)
