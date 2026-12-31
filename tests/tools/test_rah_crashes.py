"""Positive crash signatures and fail-closed stock policy, without an editor."""

from contextlib import redirect_stdout
from io import StringIO
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_build as build
import rah_compat as compat
import rah_crashes as crashes
import rah_gates as gates

MARKER = "fixture quit"


def backtrace(*functions):
    # Synthesized from the stock Windows handler's format; no machine paths.
    return ("CrashHandlerException: Program crashed\nDumping the backtrace.\n"
            + "\n".join(f"[{i}] {name} (<build>/source.cpp:42)" for i, name in enumerate(functions))
            + "\n-- END OF C++ BACKTRACE --\n")


DOCS = backtrace("DocTools::generate(int)", "EditorHelp::_gen_extensions_docs(void)",
                 "CallQueue::_call_function(void)", "CallQueue::flush(void)", "Main::cleanup(bool)")


class CrashTests(unittest.TestCase):
    def classify(self, trace=DOCS, **kwargs):
        return crashes.classify(MARKER + "\n" + trace, len(MARKER), **kwargs)

    def test_patch_derived_signatures(self):
        examples = {
            "E21.extensions-docs": DOCS,
            "E21.scene-selection": backtrace("SceneTreeEditor::_selection_changed(void)",
                                             "CallQueue::flush(void)", "Main::cleanup(bool)"),
            "E21.worldscape-ownership": backtrace("Node::queue_free(void)", "ChannelPanel::~ChannelPanel(void)",
                                                  "SceneTree::_flush_delete_queue(void)", "SceneTree::finalize(void)"),
        }
        for signature, trace in examples.items():
            with self.subTest(signature=signature):
                result = self.classify(trace)
                self.assertEqual((result.kind, result.signature, result.post_quit), ("E21", signature, True))

    def test_observed_stock_worldscape_crash(self):
        for name in ("stock_e21_worldscape.log", "stock_e21_worldscape_logging.log",
                     "stock_e21_worldscape_logging_deep.log"):
            text = (Path(__file__).parent / "fixtures" / name).read_text()
            for newline in ("\n", "\r\n"):
                captured = text.replace("\n", newline)
                result = crashes.classify(captured, captured.index(newline) + len(newline))
                self.assertEqual((result.kind, result.signature), ("E21", "E21.worldscape-ownership"))

    def test_reentrant_logging_prefix_cannot_identify_an_unrelated_fault(self):
        text = (Path(__file__).parent / "fixtures/stock_e21_worldscape_logging.log").read_text()
        for original, replacement in (("Node::queue_free", "Other::fault"),
                                      ("EditorLog::_process_message", "Other::fault"),
                                      ("[12] Node::_notification", "[12] <couldn't map PC to fn name>")):
            result = crashes.classify(text.replace(original, replacement), text.index("\n") + 1)
            self.assertEqual(result.kind, "unknown")
        result = crashes.classify(text + "[0] demo.dll!shutdown\n", text.index("\n") + 1,
                                  addon_libraries=("demo.dll",))
        self.assertEqual(result.kind, "addon")

    def test_handler_restarted_by_a_fault_while_printing(self):
        # Composed from the observed deep reentry trace: the first handler printed
        # two original frames before EditorLog faulted, then the nested handler ran.
        text = (Path(__file__).parent / "fixtures/stock_e21_worldscape_nested_header.log").read_text()
        for newline in ("\n", "\r\n"):
            captured = text.replace("\n", newline)
            result = crashes.classify(captured, captured.index(newline) + len(newline))
            self.assertEqual((result.kind, result.signature), ("E21", "E21.worldscape-ownership"))
        marker = len("RAH gate quit acknowledged\n")
        header = "CrashHandlerException: Program crashed\nDumping the backtrace.\n"
        for changed in (text.replace("[1] SceneTree::queue_delete\n", "[1] Other::fault\n", 1),
                        text.replace("[1] SceneTree::queue_delete\n", "[1] SceneTree::queue_delete\n"
                                     "[2] SceneTree::queue_delete\n", 1),
                        text.replace("[1] SceneTree::queue_delete\n", "[1] SceneTree::queue_delete\n"
                                     "-- END OF C++ BACKTRACE --\n", 1),
                        text.replace("Dumping", header + "Dumping", 1),
                        "RAH gate quit acknowledged\n" + header + DOCS):
            with self.subTest(changed=changed[:200]):
                self.assertEqual(crashes.classify(changed, marker).kind, "unknown")
        result = crashes.classify(text.replace("[1] SceneTree::queue_delete\n", "[1] demo.dll!shutdown\n", 1),
                                  marker, addon_libraries=("demo.dll",))
        self.assertEqual(result.kind, "addon")

    def test_pdb_lookup_is_local_to_the_child_and_preserves_other_isolation(self):
        with tempfile.TemporaryDirectory() as folder:
            binary = Path(folder) / "editor.exe"
            env = {"APPDATA": "<isolated>", "_NT_SYMBOL_PATH": "<unrelated>", "_NT_ALT_SYMBOL_PATH": "<unrelated>"}
            self.assertIs(crashes.symbol_env(str(binary), env), env)
            binary.with_suffix(".pdb").write_bytes(b"fixture")
            result = crashes.symbol_env(str(binary), env)
            self.assertEqual(result["_NT_SYMBOL_PATH"], str(binary.parent.resolve()))
            self.assertEqual(result["APPDATA"], "<isolated>")
            self.assertNotIn("_NT_ALT_SYMBOL_PATH", result)
            self.assertIn("_NT_ALT_SYMBOL_PATH", env)

    def test_generic_unsymbolized_partial_and_unrelated_traces_are_unknown(self):
        for trace in ("", backtrace("<couldn't map PC to fn name>"), backtrace("???"),
                      DOCS.replace("-- END OF C++ BACKTRACE --", ""),
                      DOCS.replace("DocTools::generate(int)", "OtherTools::generate(int)"),
                      DOCS.replace("Main::cleanup(bool)", "Main::iteration(void)"),
                      backtrace("Node::queue_free(void)", "CallQueue::flush(void)", "Main::cleanup(bool)"),
                      DOCS.replace("DocTools::generate(int)", "<couldn't map PC to fn name>"),
                      DOCS.replace("CallQueue::_call_function(void)", "<couldn't map PC to fn name>"),
                      "[0] EditorHelp::_gen_extensions_docs(void)\n"):
            with self.subTest(trace=trace):
                self.assertEqual(self.classify(trace).kind, "unknown")

    def test_marker_must_precede_crash_in_same_stream(self):
        for end in (None, len(DOCS) + 1):
            result = crashes.classify(DOCS + MARKER, end)
            self.assertEqual(result.kind, "unknown")
            self.assertFalse(result.post_quit)
        self.assertEqual(self.classify(DOCS + DOCS).kind, "unknown")

    def test_addon_library_and_script_frames_override_e21(self):
        for frame in ("<build>/demo.dll!extension_shutdown(void)",
                      "_exit_tree (res://addons/demo/plugin.gd:12)",
                      "_exit_tree (<build>/addons/demo/plugin.gd:12)"):
            trace = DOCS + "[0] " + frame + "\n-- END OF GDSCRIPT BACKTRACE --\n"
            result = self.classify(trace, addon_paths=("addons/demo/",), addon_libraries=("demo.dll",))
            self.assertEqual(result.kind, "addon")
        self.assertEqual(self.classify(DOCS + "[0] unrelated_demo.dll!shutdown\n",
                                      addon_libraries=("demo.dll",)).kind, "E21")
        self.assertEqual(self.classify(DOCS + backtrace("demo.dll!shutdown(void)"),
                                      addon_libraries=("demo.dll",)).kind, "addon")

    def test_addon_identity_uses_declared_library_names(self):
        with tempfile.TemporaryDirectory() as folder:
            project = Path(folder)
            addon = project / "addons/demo"
            addon.mkdir(parents=True)
            (addon / "native.gdextension").write_text('[libraries]\nwindows.debug.x86_64 = "res://addons/demo/bin/native.dll"\n')
            self.assertEqual(crashes.addon_identity(project, ("demo",)), (("addons/demo/",), ("native.dll",)))

    def evaluate(self, trace=DOCS, code=0xc0000005, before="", after="", flavor="stock"):
        notes, output = [], StringIO()
        with redirect_stdout(output):
            problems = gates.addons_stock_exit(code, flavor, True, before + MARKER + "\n" + trace + after,
                                               "fixture", notes, marker=MARKER,
                                               identity=(("addons/demo/",), ("demo.dll",)))
        return problems, notes, output.getvalue()

    def test_identified_e21_accepts_both_av_codes_without_retry(self):
        for code in crashes.AV_CODES:
            problems, notes, output = self.evaluate(code=code)
            self.assertEqual((problems, notes), ([], []))
            self.assertIn("[NOTE] stock/E21: fixture: E21.extensions-docs", output)

    def test_strict_diagnostics_and_rah_policy_are_preserved(self):
        for kwargs in ({"before": "WARNING: before quit\n"}, {"after": "ERROR: unexpected\n"},
                       {"flavor": "rah"}, {"code": -999}):
            with self.subTest(kwargs=kwargs):
                problems, notes, _ = self.evaluate(**kwargs)
                self.assertTrue(problems)
                self.assertEqual(notes, [])
        known = 'WARNING: ObjectDB instances leaked at exit (run with --verbose for details).\n'
        self.assertFalse(self.evaluate(after=known)[0])
        self.assertTrue(self.evaluate(before=known)[0])

    def test_unknown_only_is_retry_eligible_and_addon_fails_with_sanitized_frames(self):
        problems, notes, _ = self.evaluate(trace=backtrace("<couldn't map PC to fn name>"))
        self.assertTrue(problems)
        self.assertEqual(notes, ["unknown"])
        with tempfile.TemporaryDirectory() as folder:
            frame = str(Path(folder) / "addons/demo/plugin.gd") + ":12"
            problems, notes, _ = self.evaluate(trace=backtrace("demo.dll!shutdown(void) (" + frame + ")"))
            self.assertEqual(notes, [])
            self.assertIn("addon:", problems[0])
            self.assertNotIn(folder, problems[0])

    def test_compat_unknown_retry_cap_and_addon_immediate_failure(self):
        from types import SimpleNamespace
        cfg = SimpleNamespace(work=Path("work"))
        spec = compat.load_spec("joystick")
        for kind, expected in (("unknown", 3), ("addon", 1)):
            def phase(_h, _exe, _project, _env, _spec, _editor, notes):
                if kind == "unknown":
                    notes.append("unknown")
                return [kind + " crash"]
            with patch.object(compat, "prepare", return_value={}) as prepare, \
                    patch.object(compat, "phase", side_effect=phase), \
                    patch.object(gates, "isolated_env", return_value={}):
                with self.assertRaises(compat.CompatFailure):
                    compat.stock_project(gates, cfg, Path("trials"), spec, {})
                self.assertEqual(prepare.call_count, expected)

    def test_e21_in_an_earlier_phase_cannot_enable_retry_of_an_addon_crash(self):
        from types import SimpleNamespace
        spec = compat.load_spec("joystick")
        def phase(_h, _exe, _project, _env, _spec, editor, notes):
            marker = spec["loads"]["editor_marker" if editor else "game_marker"]
            trace = DOCS if editor else backtrace("demo.dll!shutdown(void)")
            return gates.addons_stock_exit(0xc0000005, "stock", True, marker + "\n" + trace,
                                          "fixture", notes, marker=marker, identity=((), ("demo.dll",)))
        with patch.object(compat, "prepare", return_value={}) as prepare, \
                patch.object(compat, "phase", side_effect=phase), \
                patch.object(gates, "isolated_env", return_value={}):
            with self.assertRaisesRegex(compat.CompatFailure, "addon:"):
                compat.stock_project(gates, SimpleNamespace(work=Path("work")), Path("trials"), spec, {})
            self.assertEqual(prepare.call_count, 1)

    def test_handoff_keeps_unexpected_shutdown_diagnostics(self):
        marker = "RAH gate quit acknowledged\n"
        text = marker + DOCS + "ERROR: unexpected after quit\n"
        result = gates.handoff_exit_output(0xc0000005, "stock", True, text, len(marker), [])
        self.assertEqual(gates.problem_lines(result, stock=True), ["ERROR: unexpected after quit"])

    def test_crash_before_marker_never_retries(self):
        notes = []
        output = DOCS + MARKER + "\n"
        self.assertTrue(gates.addons_stock_exit(0xc0000005, "stock", True, output,
                                              "fixture", notes, marker=MARKER))
        self.assertEqual(notes, [])

    def test_stock_symbols_change_fingerprint_and_require_pdbs(self):
        from types import SimpleNamespace
        cfg = SimpleNamespace(jobs="2", cache_path="", portable=False,
                              get=lambda section, key, default="": default)
        env = {"VCTOOLSVERSION": "test"}
        plain = build.build_fingerprint(cfg, env)
        stock = build.build_fingerprint(cfg, env, build.STOCK_SYMBOL_ARGS)
        self.assertNotEqual(plain, stock)
        self.assertIn("debug_symbols=yes", stock["scons_arguments"])
        self.assertIn("linkflags=/PDBALTPATH:%_PDB%", stock["scons_arguments"])
        self.assertEqual(set(build.bin_manifest(Path("unused"), symbols=True))
                         - set(build.bin_manifest(Path("unused"))), set(build.STOCK_PDBS))

    def test_stock_cache_rejects_missing_or_modified_pdb(self):
        with tempfile.TemporaryDirectory() as folder:
            out = Path(folder) / "stock"
            out.mkdir()
            names = build.bin_manifest(Path("unused"), symbols=True)
            for name in names:
                (out / name).write_bytes(b"fixture")
            marker = {"fingerprint": {"symbols": True}, "artifacts": build.artifact_hashes(out, names)}
            (out / "build.json").write_text(json.dumps(marker))
            self.assertTrue(build.stock_current(out, Path("unused"), marker["fingerprint"]))
            (out / build.STOCK_PDBS[0]).write_bytes(b"changed")
            self.assertFalse(build.stock_current(out, Path("unused"), marker["fingerprint"]))
            (out / build.STOCK_PDBS[0]).unlink()
            self.assertFalse(build.stock_current(out, Path("unused"), marker["fingerprint"]))


if __name__ == "__main__":
    unittest.main()
