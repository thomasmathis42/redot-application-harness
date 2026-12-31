"""The --headless selection in rah_gates.main(); every gate is a stub, so no editor or build runs."""
import os
import re
import sys
import tempfile
import unittest
from contextlib import ExitStack, redirect_stderr, redirect_stdout
from io import StringIO
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_gates as gates  # noqa: E402

WINDOWS_ONLY = unittest.skipUnless(os.name == "nt", "gpu and parity are Windows defaults")


class HeadlessGates(unittest.TestCase):
    def run_main(self, *arguments):
        """Run main() with every gate stubbed. The stubs keep the real signatures (autospec)."""
        names = [name for name, value in vars(gates).items()
                 if name.startswith("gate_") and name != "gate_lock" and callable(value)]
        run = SimpleNamespace(order=[], stubs={}, code=None)
        out = StringIO()
        with tempfile.TemporaryDirectory() as folder, ExitStack() as stack:
            run.cfg = SimpleNamespace(work=Path(folder))
            for name in names:
                gate = name.removeprefix("gate_")
                run.stubs[gate] = stack.enter_context(patch.object(
                    gates, name, autospec=True,
                    side_effect=lambda *args, gate=gate, **kwargs: run.order.append(gate)))
            run.compat = Mock()
            stack.enter_context(patch.dict(sys.modules, {"rah_compat": run.compat}))
            run.lock = stack.enter_context(patch.object(gates, "gate_lock", autospec=True))
            run.config = stack.enter_context(patch.object(gates.rah_build, "Config", return_value=run.cfg))
            stack.enter_context(patch.object(gates.subprocess, "Popen", side_effect=AssertionError("started a process")))
            stack.enter_context(patch.object(gates, "results", []))
            stack.enter_context(patch.object(sys, "argv", ["rah_gates.py", *arguments]))
            stack.enter_context(redirect_stdout(out))
            stack.enter_context(redirect_stderr(out))
            try:
                run.code = gates.main()
            except SystemExit as stop:
                run.code = stop.code
        run.output = out.getvalue()
        return run

    def assert_parity(self, run, *, headless):
        self.assertEqual(run.code, 0, run.output)
        parity = run.stubs["parity"]
        parity.assert_called_once()
        cfg, tmp = parity.call_args.args
        self.assertIs(cfg, run.cfg)
        self.assertEqual(tmp.parent, run.cfg.work)
        self.assertIs(cfg.headless, headless)

    def test_headless_reaches_parity_and_leaves_unit_alone(self):
        run = self.run_main("unit", "parity", "--headless")
        self.assert_parity(run, headless=True)
        self.assertEqual(run.order, ["unit", "parity"])
        self.assertEqual(run.stubs["unit"].call_args.args, run.stubs["parity"].call_args.args)

    def test_parity_without_the_flag_keeps_full_coverage(self):
        run = self.run_main("parity")
        self.assert_parity(run, headless=False)
        self.assertEqual(run.order, ["parity"])

    def test_headless_refuses_graphical_or_spec_driven_gates_before_any_work(self):
        for gate in ("gpu", "compat", "compat:cubism", "compat:spout", "cubism", "unknown"):
            with self.subTest(gate):
                run = self.run_main("--headless", "unit", gate)
                self.assertEqual(run.code, 2, run.output)
                self.assertIn("unsupported with --headless: " + gate, run.output)
                run.config.assert_not_called()
                run.lock.assert_not_called()
                run.compat.run.assert_not_called()
                self.assertEqual(run.order, [])

    def test_headless_defaults_never_run_gpu(self):
        run = self.run_main("--headless")
        self.assertEqual(run.code, 0, run.output)
        expected = ("boundary unit api run mcp protocol edit nodes differential handoff live playtest "
                    "addons adapters restart isolation paths").split()
        if os.name == "nt":
            expected.append("parity")
        self.assertEqual(run.order, expected)
        self.assertIn("headless gates passed", run.output)

    def test_explicit_upstream_editor(self):
        run = self.run_main("--headless", "--upstream-editor", "candidate", "upstream")
        self.assertEqual(run.code, 0, run.output)
        self.assertEqual(run.order, ["upstream"])
        self.assertEqual(run.stubs["upstream"].call_args.args[2], Path("candidate"))

    def test_headless_client_refuses_gpu_and_disables_mode_switch(self):
        cfg = SimpleNamespace(work=Path("build"), headless=True)
        args = (cfg, Path("project"), Path("data"), "shared")
        with patch.object(gates, "MCPClient") as client:
            with self.assertRaisesRegex(RuntimeError, "--headless"):
                gates.start_client(*args, mode="gpu")
            client.assert_not_called()
            gates.start_client(*args, allow_mode_switch=True)
            self.assertNotIn("--allow-mode-switch", client.call_args.args[0])
            cfg.headless = False
            gates.start_client(*args, allow_mode_switch=True)
            self.assertIn("--allow-mode-switch", client.call_args.args[0])

    @WINDOWS_ONLY
    def test_windows_headless_defaults_run_parity_and_report_the_gpu_skip(self):
        run = self.run_main("--headless")
        self.assert_parity(run, headless=True)
        self.assertNotIn("gpu", run.order)
        skips = [line for line in run.output.splitlines()
                 if re.search(r"\bgpu\b", line, re.I) and re.search(r"skip|not run", line, re.I)]
        self.assertTrue(skips, run.output)

    @WINDOWS_ONLY
    def test_windows_ordinary_defaults_keep_gpu_and_full_parity(self):
        run = self.run_main()
        self.assert_parity(run, headless=False)
        self.assertEqual(run.order.count("gpu"), 1)


if __name__ == "__main__":
    unittest.main()
