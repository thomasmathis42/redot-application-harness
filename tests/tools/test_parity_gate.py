"""Adversarial checks for the release-parity gate's helpers; no templates or editors."""
import configparser
import copy
import hashlib
import json
import re
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_gates as gates  # noqa: E402
from gates import parity  # noqa: E402

FIXTURE = Path(__file__).resolve().parents[2] / "tests" / "fixtures" / "playtest"


def good_runs():
    template = {"ended_by": "exited", "exit_code": 10, "errors": [], "warnings": [],
                "log": ["RAH_FIXTURE_START", "RAH_FIXTURE_AUTOPLAY rah_classes=false",
                        "RAH_FIXTURE_PHYSICS 1", "RAH_FIXTURE_OUTCOME win frame=83"]}
    data = {"ended_by": "exited", "exit_code": 10, "errors": [], "warnings": [],
            "log": ["RAH_FIXTURE_START", "RAH_FIXTURE_AUTOPLAY rah_classes=true",
                    "RAH_FIXTURE_PHYSICS 1", "RAH_FIXTURE_OUTCOME win frame=83"]}
    return template, data


class ParityCompareTests(unittest.TestCase):
    def test_matching_runs_have_no_problems(self):
        self.assertEqual(gates.parity_compare(*good_runs()), [])

    def test_every_divergence_is_reported(self):
        cases = {
            "frame": lambda t, d: d["log"].__setitem__(3, "RAH_FIXTURE_OUTCOME win frame=84"),
            "outcome kind": lambda t, d: d["log"].__setitem__(3, "RAH_FIXTURE_OUTCOME loss frame=83"),
            "template exit": lambda t, d: t.update(exit_code=0),
            "data exit": lambda t, d: d.update(exit_code=11),
            "template ended": lambda t, d: t.update(ended_by="duration"),
            "data ended": lambda t, d: d.update(ended_by="crash"),
            "template error": lambda t, d: t.update(errors=[{"message": "x"}]),
            "data error": lambda t, d: d.update(errors=[{"message": "x"}]),
            "template warning": lambda t, d: t.update(warnings=[{"message": "x"}]),
            "rah in template": lambda t, d: t["log"].__setitem__(1, "RAH_FIXTURE_AUTOPLAY rah_classes=true"),
            "no rah in playtest": lambda t, d: d["log"].__setitem__(1, "RAH_FIXTURE_AUTOPLAY rah_classes=false"),
            "start missing": lambda t, d: t["log"].remove("RAH_FIXTURE_START"),
            "outcome missing": lambda t, d: d["log"].pop(),
            "outcome twice": lambda t, d: t["log"].append("RAH_FIXTURE_OUTCOME win frame=83"),
            "unreasonable frame": lambda t, d: (t["log"].__setitem__(3, "RAH_FIXTURE_OUTCOME win frame=3"),
                                                d["log"].__setitem__(3, "RAH_FIXTURE_OUTCOME win frame=3")),
        }
        for name, change in cases.items():
            template, data = good_runs()
            change(template, data)
            with self.subTest(name):
                self.assertNotEqual(gates.parity_compare(template, data), [])

    def test_data_mode_chunks_hold_several_lines(self):
        _, data = good_runs()
        data["log"] = ["Redot Engine v26.3.stable.custom_build.x - https://redotengine.org"+"\n", "RAH_FIXTURE_START",
                       "RAH_FIXTURE_AUTOPLAY rah_classes=true"+"\n"+"RAH_FIXTURE_PHYSICS 1", "RAH_FIXTURE_OUTCOME win frame=83" + "\r\n"]
        template, _ = good_runs()
        self.assertEqual(gates.parity_compare(template, data), [])

    def test_log_facts_ignore_lookalike_lines(self):
        facts = gates.parity_log_facts(["x RAH_FIXTURE_OUTCOME win frame=1", "RAH_FIXTURE_OUTCOME win frame=2 ", 7,
                                        "RAH_FIXTURE_OUTCOME loss frame=5"])
        self.assertEqual(facts["outcome"], [("loss", 5)])


class ParityExportTests(unittest.TestCase):
    def export(self, root: Path):
        folder = root / "runs" / "export-1"
        folder.mkdir(parents=True)
        files = []
        for name, data in (("Game.exe", b"exe"), ("Game.pck", b"pck")):
            (folder / name).write_bytes(data)
            files.append({"name": name, "path": str(folder / name), "size": len(data),
                          "sha256": hashlib.sha256(data).hexdigest()})
        return {"output_dir": str(folder), "output": "Game.exe", "files": files, "errors": [], "warnings": []}

    def test_clean_export_passes_and_each_defect_fails(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            workspace = root / "workspace" / "project"
            workspace.mkdir(parents=True)
            export = self.export(root)
            self.assertEqual(gates.parity_export_problems(export, workspace), [])
            changes = {
                "errors": lambda e: e.update(errors=[{"message": "x"}]),
                "warnings": lambda e: e.update(warnings=[{"message": "x"}]),
                "no files": lambda e: e.update(files=[]),
                "no pack": lambda e: e.update(files=e["files"][:1]),
                "bad hash": lambda e: e["files"][0].update(sha256="0" * 64),
                "bad size": lambda e: e["files"][1].update(size=99),
                "empty file": lambda e: e["files"][1].update(size=0),
                "outside": lambda e: e["files"][0].update(path=str(root / "elsewhere.exe")),
                "inside workspace": lambda e: e.update(output_dir=str(workspace / "out")),
                "relative folder": lambda e: e.update(output_dir="runs"),
            }
            for name, change in changes.items():
                broken = copy.deepcopy(export)
                change(broken)
                with self.subTest(name):
                    self.assertNotEqual(gates.parity_export_problems(broken, workspace), [])


class ParitySandboxLogTests(unittest.TestCase):
    def test_export_filenames_are_not_diagnostics(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            log = root / "sandbox-1.log"
            progress = "[  98% ] \x1b[1msavepack\x1b[22m | Storing File: res://art/warning.tres.remap\n"
            log.write_text(progress + "[  80% ] savepack | Storing File: res://export-123-error.res\n")
            self.assertEqual(gates.parity_sandbox_diagnostics(root, []), [])
            for warning in ("WARNING: res://art/warning.tres", "ERROR: " + progress, progress.rstrip() + " WARNING: failed"):
                log.write_text(progress + warning)
                with self.subTest(warning):
                    self.assertNotEqual(gates.parity_sandbox_diagnostics(root, []), [])

    def test_logs_and_stderr_must_be_clean(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            self.assertEqual(gates.parity_sandbox_diagnostics(root, []), ["sandbox log missing"])
            log = root / "workspaces" / "p" / "s" / "logs" / "sandbox-1.log"
            log.parent.mkdir(parents=True)
            log.write_text("Redot started\nexport done\n")
            self.assertEqual(gates.parity_sandbox_diagnostics(root, ["[rah] sandbox exited"]), [])
            for text in ("WARNING: x", "ERROR: x", "\x1b[33mwarning: x\x1b[0m", "SCRIPT ERROR: x", "ObjectDB instances leaked at exit"):
                log.write_text("clean\n" + text + "\n")
                with self.subTest(text):
                    self.assertNotEqual(gates.parity_sandbox_diagnostics(root, []), [])
            log.write_text("clean\n")
            self.assertNotEqual(gates.parity_sandbox_diagnostics(root, ["ERROR: from stderr"]), [])


CLEAN_EXIT = "[rah] the sandbox exited on shutdown (exit code 0)"


def session_logs(data: Path, texts, session="s") -> Path:
    """Write sandbox-1.log onwards into one session's log folder."""
    logs = data / "workspaces" / "p" / session / "logs"
    logs.mkdir(parents=True, exist_ok=True)
    for number, text in enumerate(texts, 1):
        (logs / f"sandbox-{number}.log").write_text(text)
    return logs


class ParityLaunchCountTests(unittest.TestCase):
    def test_missing_duplicate_and_nonzero_shutdowns_fail(self):
        self.assertEqual(parity.parity_shutdown_problems([CLEAN_EXIT] * 2, 2), [])
        for lines in ([], [CLEAN_EXIT] * 2, [CLEAN_EXIT.replace("code 0", "code 1")]):
            self.assertTrue(parity.parity_shutdown_problems(lines, 1))

    def check(self, data: Path, launches):
        return gates.parity_sandbox_diagnostics(data, [], launches)

    def test_exactly_the_expected_nonempty_logs_pass(self):
        with tempfile.TemporaryDirectory() as folder:
            data = Path(folder)
            self.assertEqual(self.check(data, 1), ["sandbox log missing"])
            # Ten logs also cover names that do not sort in number order.
            logs = session_logs(data, ["clean"] * 10)
            self.assertEqual(self.check(data, 10), [])
            for launches in (9, 11):
                with self.subTest(launches=launches):
                    self.assertEqual(self.check(data, launches), [f"sandbox logs are not exactly 1 to {launches} in one session"])
            (logs / "sandbox-4.log").rename(logs / "sandbox-11.log")
            self.assertNotEqual(self.check(data, 10), [])

    def test_an_empty_log_fails_only_a_counted_check(self):
        for text in ("", " \n"):
            with self.subTest(repr(text)), tempfile.TemporaryDirectory() as folder:
                session_logs(Path(folder), ["clean", text])
                self.assertEqual(self.check(Path(folder), 2), ["sandbox log is empty"])
                self.assertEqual(self.check(Path(folder), None), [])

    def test_a_wrong_count_does_not_hide_a_diagnostic(self):
        with tempfile.TemporaryDirectory() as folder:
            session_logs(Path(folder), ["", "WARNING: x"])
            self.assertEqual(self.check(Path(folder), 3), ["sandbox logs are not exactly 1 to 3 in one session",
                                                           "sandbox log is empty", "sandbox session has errors or warnings"])

    def test_logs_split_across_sessions_fail(self):
        with tempfile.TemporaryDirectory() as folder:
            data = Path(folder)
            session_logs(data, ["clean"])
            other = session_logs(data, [], "other")
            (other / "sandbox-2.log").write_text("clean")
            self.assertNotEqual(self.check(data, 2), [])

    def test_a_nested_verifier_workspace_is_scanned_but_not_counted(self):
        with tempfile.TemporaryDirectory() as folder:
            data = Path(folder)
            nested = session_logs(data, ["clean"]).parent / "user" / "temp" / "t" / "data"
            verifier = session_logs(nested, ["clean"], "verify")
            self.assertEqual(self.check(data, 1), [])
            (verifier / "sandbox-1.log").write_text("ERROR: x")
            self.assertEqual(self.check(data, 1), ["sandbox session has errors or warnings"])


class ParityReusedLogTests(unittest.TestCase):
    """Launchers that share a session keep each other's logs, and every one of them is checked."""

    def client(self, data: Path, number: int, text: str, code: int = 0):
        def close(*args):
            logs = session_logs(data, [])
            (logs / f"sandbox-{number}.log").write_text(text)
            return code
        return SimpleNamespace(close=close, stderr=[CLEAN_EXIT])

    def deliver(self, root: Path, texts, *, headless=True, mode="data", numbers=(1, 2)):
        data, problems = root / "data", []
        cfg = SimpleNamespace(work=root / "work", path=root / "config.ini", headless=headless)
        clients = [self.client(data, number, text) for number, text in zip(numbers, texts)]
        with patch.object(parity, "start_client", side_effect=clients) as start, \
                patch.object(parity, "initialize"), patch.object(parity, "addons_call", return_value={"mode": mode}):
            for launches, _ in enumerate(texts, 1):
                with parity.parity_delivery_session(cfg, root / "portable", root / "fixture", data, root / "out", problems, launches):
                    pass
        return problems, start

    def test_each_delivery_session_must_be_clean(self):
        dirty = "sandbox session has errors or warnings"
        # The second check reads the first log again, so an authoring diagnostic is reported twice.
        for texts, expected in ((("clean", "clean"), []), (("WARNING: authoring", "clean"), [dirty] * 2),
                                (("clean", "ERROR: restart"), [dirty]), (("clean", ""), ["sandbox log is empty"])):
            with self.subTest(texts), tempfile.TemporaryDirectory() as folder:
                self.assertEqual(self.deliver(Path(folder), texts)[0], expected)

    def test_a_restart_that_replaces_the_first_log_fails(self):
        with tempfile.TemporaryDirectory() as folder:
            self.assertEqual(self.deliver(Path(folder), ("clean", "clean"), numbers=(1, 1))[0],
                             ["sandbox logs are not exactly 1 to 2 in one session"])

    def test_portable_sessions_keep_the_headless_flag_and_data_mode(self):
        for headless in (True, False):
            with self.subTest(headless), tempfile.TemporaryDirectory() as folder:
                _, start = self.deliver(Path(folder), ["clean"], headless=headless)
                self.assertIs(start.call_args.args[0].headless, headless)
                self.assertEqual(start.call_args.args[0].work, Path(folder) / "portable")
                self.assertEqual(start.call_args.kwargs["mode"], "data")
        with tempfile.TemporaryDirectory() as folder, self.assertRaisesRegex(RuntimeError, "data mode"):
            self.deliver(Path(folder), ["clean"], mode="gpu")


class ChannelStub:
    """The channel supervisor's editors as log files only; nothing is started.
    `shutdown` maps an editor's number to what it prints as it quits, after the client's last call."""

    def __init__(self, data: Path, shutdown: dict, reuse: bool):
        self.data, self.shutdown, self.reuse = data, shutdown, reuse
        self.dirty = False
        self.started = 0
        self.running = None
        self.stderr = []

    def quit(self):
        if self.running:
            number, log = self.running
            log.write_text(self.shutdown.get(number, "started\nstopped\n"))
            self.stderr.append(CLEAN_EXIT)
            self.running = None

    def launch(self, count: int):
        for _ in range(count):
            self.quit()
            self.started += 1
            log = session_logs(self.data, []) / f"sandbox-{1 if self.reuse else self.started}.log"
            log.write_text("started\n")
            self.running = self.started, log

    def connect(self, *args):
        self.stderr = []
        # The second supervisor finds the refused release current, so it starts two editors.
        self.launch(2 if self.started else 1)
        return self

    def close(self):
        self.quit()
        return 0

    def request(self, client, method, params, expect=()):
        if method == "tools/list":
            self.launch(2 if "rollback" in expect else 1)
            return {"result": {"tools": [None]}}
        if params["name"] == "node_set_property":
            self.dirty = True
        elif params["name"] == "scene_save":
            self.dirty = False
        return {"result": {"structuredContent": {
            "upgrade_ready": not self.dirty, "projects": ["initial", "other"],
            "pid": self.started, "build_id": "b", "tool_count": 1,
            "session": "upgrade", "project": {"path": "p"}, "value": "retained"}}}


class ParityChannelLogTests(unittest.TestCase):
    DIRTY = "sandbox session has errors or warnings"

    def test_channel_requires_exact_notices_before_reply(self):
        deferred = {"method": "notifications/message", "params": {"data": "Upgrade deferred."}}
        refresh = {"method": "notifications/tools/list_changed"}
        other = {"method": "notifications/message", "params": {"data": "unexpected"}}
        reply = {"id": 7, "result": {}}

        def request(messages):
            client = SimpleNamespace(send=lambda *_: 7,
                                     wait_for=lambda accept, _: next((m for m in messages if accept(m)), None))
            return parity.parity_channel_request(client, "tools/list", {}, ("deferred", "refresh"))

        self.assertEqual(request([deferred, refresh, reply]), reply)
        for messages in ([refresh, deferred, reply], [deferred, refresh, refresh, reply],
                         [deferred, reply, refresh], [other, refresh, reply], [deferred, refresh]):
            with self.subTest(messages=messages), self.assertRaises(parity.AddonsFailure):
                request(messages)

    def run_channel(self, shutdown=None, *, reuse=False):
        with tempfile.TemporaryDirectory() as folder:
            tmp = Path(folder)
            root, channel = tmp / "rah", tmp / "channel"
            root.mkdir()
            channel.mkdir()
            (root / "README.md").write_text("x")
            (root / "build.json").write_text("{}")
            stub = ChannelStub(tmp / "channel-data", shutdown or {}, reuse)
            keys = []

            def publish(*args):
                keys.append(f"release-{len(keys) + 1}")
                (channel / "channel.json").write_text(json.dumps(
                    {"current": keys[-1], "previous": keys[-2] if len(keys) > 1 else None}))
                return keys[-1]

            with patch("rah_package.installed_files", return_value={}), patch("rah_package.publish_channel", side_effect=publish), \
                    patch("gates.common.MCPClient", side_effect=stub.connect), \
                    patch("gates.common.isolated_env", return_value={}), \
                    patch.object(parity, "initialize", return_value={"result": {}}), \
                    patch.object(parity, "parity_channel_request", side_effect=stub.request):
                return parity.parity_channel(root, tmp), stub.started

    def test_six_clean_editors_pass(self):
        self.assertEqual(self.run_channel(), ([], 6))

    def test_a_shutdown_diagnostic_in_any_editor_is_reported(self):
        # 3 and 5 are the refused candidates; 1 and 2 quit only when the next release replaces them.
        for number in range(1, 7):
            for text in ("WARNING: x", "ERROR: x", "ObjectDB instances leaked at exit"):
                with self.subTest(number=number, text=text):
                    problems, _ = self.run_channel({number: "started\n" + text + "\n"})
                    self.assertIn("channel fallback " + self.DIRTY, problems)
                    self.assertEqual("channel upgrade " + self.DIRTY in problems, number <= 4)

    def test_an_empty_candidate_log_is_reported(self):
        for number in (3, 5):
            with self.subTest(number):
                self.assertIn("channel fallback sandbox log is empty", self.run_channel({number: ""})[0])

    def test_a_launcher_that_reuses_the_first_log_is_reported(self):
        self.assertEqual(self.run_channel(reuse=True)[0], [
            "channel upgrade sandbox logs are not exactly 1 to 4 in one session",
            "channel fallback sandbox logs are not exactly 1 to 6 in one session"])


class ParityFixtureTests(unittest.TestCase):
    def test_preset_is_a_clean_unsigned_windows_export(self):
        parser = configparser.ConfigParser(interpolation=None)
        parser.read(FIXTURE / "export_presets.cfg", encoding="utf-8")
        preset, options = parser["preset.0"], parser["preset.0.options"]
        self.assertEqual(preset["name"].strip('"'), gates.PARITY_PRESET)
        self.assertEqual(preset["platform"].strip('"'), "Windows Desktop")
        self.assertEqual(options["binary_format/embed_pck"], "false")
        self.assertEqual(options["binary_format/architecture"].strip('"'), "x86_64")
        self.assertEqual(options["codesign/enable"], "false")
        self.assertEqual(options["application/modify_resources"], "false")
        self.assertNotIn("keystore", (FIXTURE / "export_presets.cfg").read_text())

    def test_signed_preset_extends_the_fixture_presets(self):
        text = (FIXTURE / "export_presets.cfg").read_text(encoding="utf-8") + gates.PARITY_SIGNED_PRESET
        parser = configparser.ConfigParser(interpolation=None)
        parser.read_string(text)
        self.assertEqual(parser["preset.1"]["name"].strip('"'), gates.PARITY_SIGNED)
        self.assertEqual(parser["preset.1.options"]["codesign/enable"], "true")
        self.assertEqual(parser["preset.1.options"]["codesign/identity"], '""')
        # An explicit identity type with no identity is the signing gap; automatic selection is not.
        self.assertEqual(parser["preset.1.options"]["codesign/identity_type"], "1")

    def test_auto_sign_and_custom_presets_are_contiguous_and_distinct(self):
        text = ((FIXTURE / "export_presets.cfg").read_text(encoding="utf-8") + gates.PARITY_SIGNED_PRESET
                + gates.PARITY_AUTO_SIGN_PRESET + gates.parity_custom_preset("templates/custom.exe"))
        parser = configparser.ConfigParser(interpolation=None)
        parser.read_string(text)
        self.assertEqual([parser[f"preset.{i}"]["name"].strip('"') for i in range(4)],
                         [gates.PARITY_PRESET, gates.PARITY_SIGNED, gates.PARITY_AUTO_SIGN, gates.PARITY_CUSTOM])
        self.assertEqual(parser["preset.2.options"]["codesign/enable"], "true")
        self.assertEqual(parser["preset.2.options"]["codesign/identity_type"], "0")
        self.assertEqual(parser["preset.3.options"]["codesign/enable"], "false")
        self.assertEqual(parser["preset.3.options"]["custom_template/release"], '"templates/custom.exe"')
        self.assertEqual(parser["preset.3.options"]["custom_template/debug"], '""')

    def test_autoplay_script_matches_the_gate(self):
        script = (FIXTURE / "scripts" / "game_state.gd").read_text(encoding="utf-8")
        codes = dict(re.findall(r'"(win|loss)": (\d+)', script.split("EXIT_CODES", 1)[1].split("\n", 1)[0]))
        self.assertEqual({k: int(v) for k, v in codes.items()}, gates.PARITY_EXIT)
        for token in ("--rah-autoplay", "--rah-hang", "--rah-nonce=", "--rah-args", "--rah-spam", "RAH_FIXTURE_OUTCOME",
                      "RAH_FIXTURE_AUTOPLAY rah_classes=", "RAH_FIXTURE_NONCE ", "RAH_FIXTURE_ARGS ", "RAH_FIXTURE_ENV leaked=", "RAH_PARITY_PROBE"):
            self.assertIn(token, script)
        # More than 100 MB of log: lines times width.
        lines = int(re.search(r"SPAM_LINES := (\d+)", script).group(1))
        width = int(re.search(r"SPAM_WIDTH := (\d+)", script).group(1))
        self.assertGreater(lines * (width + 1), 100_000_000)
        # Autoplay and hang stay off unless asked for, so the playtest gate is unaffected.
        self.assertIn("var autoplay: bool = false", script)
        self.assertIn("var hang: bool = false", script)

    def test_fixture_declares_no_machine_paths(self):
        for path in FIXTURE.rglob("*"):
            if path.is_file():
                self.assertNotRegex(path.read_text(encoding="utf-8", errors="ignore"), r"(?<![A-Za-z])[A-Za-z]:[\\/]")


class ParityFreshnessTests(unittest.TestCase):
    NONCE = "0123456789abcdef"

    def run_result(self, runs: Path, **changes):
        folder = runs / "export-3-4242-00ff00ff00ff00ff"
        folder.mkdir(parents=True, exist_ok=True)
        result = {"export": {"output_dir": str(folder)},
                  "log": ["RAH_FIXTURE_START", f"RAH_FIXTURE_NONCE {self.NONCE}", "RAH_FIXTURE_AUTOPLAY rah_classes=false",
                          "RAH_FIXTURE_ENV leaked=false", "RAH_FIXTURE_OUTCOME win frame=83"]}
        result.update(changes)
        return result

    def test_log_facts_collect_nonce_and_environment_lines(self):
        facts = gates.parity_log_facts(["RAH_FIXTURE_NONCE 0123456789abcdef", "x RAH_FIXTURE_NONCE 0123456789abcdee",
                                        "RAH_FIXTURE_NONCE short", "RAH_FIXTURE_ENV leaked=true", "RAH_FIXTURE_ENV leaked=false"])
        self.assertEqual(facts["nonce"], [self.NONCE])
        self.assertEqual(facts["leaked"], [True, False])

    def test_a_fresh_clean_run_has_no_problems(self):
        with tempfile.TemporaryDirectory() as folder:
            runs = Path(folder)
            self.assertEqual(gates.parity_fresh_problems(self.run_result(runs), self.NONCE, runs, set()), [])

    def test_each_staleness_or_leak_is_reported(self):
        with tempfile.TemporaryDirectory() as folder:
            runs = Path(folder)
            stale_log = ["RAH_FIXTURE_START", "RAH_FIXTURE_NONCE ffffffffffffffff", "RAH_FIXTURE_ENV leaked=false"]
            cases = {
                "other nonce": dict(log=stale_log),
                "no nonce": dict(log=["RAH_FIXTURE_ENV leaked=false"]),
                "two nonces": dict(log=stale_log + [f"RAH_FIXTURE_NONCE {self.NONCE}", "RAH_FIXTURE_ENV leaked=false"]),
                "leak": dict(log=[f"RAH_FIXTURE_NONCE {self.NONCE}", "RAH_FIXTURE_ENV leaked=true"]),
                "no environment line": dict(log=[f"RAH_FIXTURE_NONCE {self.NONCE}"]),
                "predictable folder": dict(export={"output_dir": str(runs / "export-1-2")}),
                "no folder": dict(export={}),
                "elsewhere": dict(export={"output_dir": str(runs / "sub" / "export-3-4242-00ff00ff00ff00ff")}),
            }
            for name, change in cases.items():
                with self.subTest(name):
                    self.assertNotEqual(gates.parity_fresh_problems(self.run_result(runs, **change), self.NONCE, runs, set()), [])
            with self.subTest("reuse"):
                seen = set()
                self.assertEqual(gates.parity_fresh_problems(self.run_result(runs), self.NONCE, runs, seen), [])
                self.assertIn("a run folder was reused", gates.parity_fresh_problems(self.run_result(runs), self.NONCE, runs, seen))


class ParityLogBoundTests(unittest.TestCase):
    def good(self):
        return {"log_bytes": 110_000_000, "truncated": True, "seconds": 8.0,
                "log": ["RAH_FIXTURE_START"] + ["S" * 16384] * 10 + ["RAH_FIXTURE_OUTCOME win frame=83"]}

    def test_a_capped_truncated_result_passes(self):
        self.assertEqual(gates.parity_log_bound_problems(self.good(), 20.0), [])

    def test_each_defect_is_reported(self):
        cases = {
            "small": lambda r: r.update(log_bytes=1000),
            "not truncated": lambda r: r.pop("truncated"),
            "too many lines": lambda r: r.update(log=r["log"] + ["x"] * 2000),
            "long line": lambda r: r["log"].append("x" * 16385),
            "no outcome": lambda r: r.update(log=r["log"][:-1]),
            "slow": lambda r: None,
        }
        for name, change in cases.items():
            run = self.good()
            change(run)
            elapsed = 60.0 if name == "slow" else 20.0
            with self.subTest(name):
                self.assertNotEqual(gates.parity_log_bound_problems(run, elapsed), [])


def build_pack(entries, *, flags=0):
    """Make a small version 3 pack with an optional digest override for each payload."""
    body, directory = b"", b""
    for key, payload, *override in entries:
        md5 = override[0] if override else hashlib.md5(payload).digest()
        raw = key.encode() + b"\0"
        raw += b"\0" * (-len(raw) % 4)
        directory += struct.pack("<I", len(raw)) + raw + struct.pack("<QQ16sI", len(body), len(payload), md5, 0)
        body += payload
    head = b"GDPC" + struct.pack("<I", 3) + b"\0" * 12 + struct.pack("<IQQ", flags, 40, 40 + len(body))
    return head + body + struct.pack("<I", len(entries)) + directory


class ParityOrderTests(unittest.TestCase):
    TEXTURE = "res://.godot/imported/" + parity.PARITY_ORDER_TEXTURE + "-0123.ctex"
    BLOB = b"ECFG" + struct.pack("<I", 1) + b"settings"
    SETTINGS = ("project.binary", BLOB)

    def entries(self, settings=(SETTINGS,)):
        items = [(self.TEXTURE, b"texture")]
        items += [("res://" + name + "c", name.encode()) for name in parity.PARITY_ORDER_SCRIPTS]
        return items + list(settings)

    def test_good_packs_pass(self):
        self.assertEqual(parity.parity_order_problems(build_pack(self.entries())), [])
        # Prefixed script keys, the unprefixed source name and the settings placed first are all fine.
        entries = [self.SETTINGS, (".godot/imported/" + parity.PARITY_ORDER_TEXTURE + "-1.ctex", b"t")]
        entries += [(name, b"s") for name in parity.PARITY_ORDER_SCRIPTS]
        self.assertEqual(parity.parity_order_problems(build_pack(entries)), [])

    def test_good_texture_pack_passes(self):
        pack = build_pack([("zz_s3tc.ctex", b"texture"), self.SETTINGS])
        self.assertEqual(parity.parity_order_problems(pack, texture="zz_s3tc.ctex"), [])
        self.assertEqual(parity.parity_order_problems(build_pack([("res://zz_s3tc.ctex", b"t"), self.SETTINGS]),
                                                     texture="zz_s3tc.ctex"), [])

    def test_unordered_and_malformed_packs_still_fail(self):
        entries = self.entries()
        self.assertNotEqual(parity.parity_order_problems(build_pack(entries[1:] + entries[:1])), [])
        self.assertNotEqual(parity.parity_order_problems(build_pack(entries[:2] + [self.SETTINGS])), [])
        self.assertNotEqual(parity.parity_order_problems(build_pack(entries + [entries[0]])), [])
        self.assertNotEqual(parity.parity_order_problems(b"GDPC"), [])
        self.assertNotEqual(parity.parity_order_problems(build_pack(entries, flags=1)), [])
        self.assertNotEqual(parity.parity_order_problems(build_pack(entries)[:-20]), [])
        self.assertNotEqual(parity.parity_order_problems(build_pack([("zz_s3tc.ctex", b"t"), self.SETTINGS]),
                                                        texture="other.ctex"), [])

    def test_each_settings_defect_fails_both_branches(self):
        bad = {
            "missing": (),
            "duplicate": (self.SETTINGS, ("res://project.binary", self.BLOB)),
            "empty": (("project.binary", b""),),
            "corrupt": (("project.binary", self.BLOB, hashlib.md5(b"other").digest()),),
            "no magic": (("project.binary", b"binary settings"),),
            "header only": (("project.binary", self.BLOB[:8]),),
            "extra text settings": (self.SETTINGS, ("project.godot", b"[application]\n")),
            "prefixed text settings": (self.SETTINGS, ("res://project.godot", b"[application]\n")),
            "text settings only": (("project.godot", b"[application]\n"),),
        }
        for name, settings in bad.items():
            with self.subTest(name):
                self.assertNotEqual(parity.parity_order_problems(build_pack(self.entries(settings))), [])
                self.assertNotEqual(parity.parity_order_problems(
                    build_pack([("zz_s3tc.ctex", b"texture")] + list(settings)), texture="zz_s3tc.ctex"), [])

    def test_payload_text_mentioning_project_godot_is_legitimate(self):
        settings = (("project.binary", self.BLOB + b" see project.godot and res://project.godot"),)
        entries = self.entries(settings) + [("res://notes.txt", b"project.godot is not packed")]
        self.assertEqual(parity.parity_order_problems(build_pack(entries)), [])
        self.assertEqual(parity.parity_order_problems(
            build_pack([("zz_s3tc.ctex", b"project.godot")] + list(settings)), texture="zz_s3tc.ctex"), [])


class ParityGateTests(unittest.TestCase):
    def test_missing_inputs_fail_without_running(self):
        with patch.object(gates, "record") as record, patch("rah_templates.inputs", return_value=None), \
                patch.object(gates, "parity_refusals") as refusals, patch.object(gates, "parity_export_run") as run, \
                patch.object(gates, "parity_extension_run") as extension, patch.object(gates, "parity_groups") as groups, \
                patch("gates.parity.parity_collision") as collision, patch.object(gates, "parity_delivery") as delivery, \
                patch("gates.parity.parity_delivery_gpu") as gpu:
            gates.gate_parity(SimpleNamespace(), Path("scratch"))
        refusals.assert_not_called()
        run.assert_not_called()
        extension.assert_not_called()
        groups.assert_not_called()
        collision.assert_not_called()
        delivery.assert_not_called()
        gpu.assert_not_called()
        gate, ok, detail = record.call_args.args
        self.assertEqual((gate, ok), ("parity", False))
        self.assertTrue(detail.startswith("not run: inputs missing"))

    def test_unreadable_archive_fails_without_running(self):
        with tempfile.TemporaryDirectory() as folder:
            archive = Path(folder) / "templates.tpz"
            archive.write_bytes(b"not a zip")
            with patch.object(gates, "record") as record, patch("rah_templates.inputs", return_value=(archive, "0" * 128)), \
                    patch.object(gates, "parity_refusals") as refusals:
                gates.gate_parity(SimpleNamespace(), Path("scratch"))
        refusals.assert_not_called()
        self.assertEqual(record.call_args.args[:2], ("parity", False))
        self.assertIn("not run", record.call_args.args[2])

    def test_all_phases_run_and_their_problems_are_reported(self):
        import zipfile
        with tempfile.TemporaryDirectory() as folder:
            archive = Path(folder) / "templates.tpz"
            with zipfile.ZipFile(archive, "w") as z:
                z.writestr("templates/version.txt", "1.2.stable\n")
            with patch.object(gates, "record") as record, patch("rah_templates.inputs", return_value=(archive, "0" * 128)), \
                    patch.object(gates, "parity_refusals", return_value=["refusals failed"]) as refusals, \
                    patch.object(gates, "parity_export_run", return_value=["run failed", "refusals failed"]) as run, \
                    patch.object(gates, "parity_extension_run", return_value=["extension failed"]) as extension, \
                    patch.object(gates, "parity_groups", return_value=["group failed"]) as groups, \
                    patch("gates.parity.parity_collision", return_value=["collision failed"]) as collision, \
                    patch.object(gates, "parity_delivery", return_value=["delivery failed"]) as delivery, \
                    patch("gates.parity.parity_delivery_gpu", return_value=["GPU delivery failed"]) as gpu:
                gates.gate_parity(SimpleNamespace(), Path("scratch"))
        self.assertEqual(refusals.call_args.args[2], "1.2.stable")
        run.assert_called_once()
        extension.assert_called_once()
        groups.assert_called_once()
        collision.assert_called_once()
        delivery.assert_called_once()
        gpu.assert_called_once()
        self.assertEqual(record.call_args.args, ("parity", False, "refusals failed; run failed; extension failed; group failed; collision failed; delivery failed; GPU delivery failed"))

    def test_clean_phases_pass(self):
        import zipfile
        with tempfile.TemporaryDirectory() as folder:
            archive = Path(folder) / "templates.tpz"
            with zipfile.ZipFile(archive, "w") as z:
                z.writestr("templates/version.txt", "1.2.stable\n")
            with patch.object(gates, "record") as record, patch("rah_templates.inputs", return_value=(archive, "0" * 128)), \
                    patch.object(gates, "parity_refusals", return_value=[]), patch.object(gates, "parity_export_run", return_value=[]), \
                    patch.object(gates, "parity_extension_run", return_value=[]), patch.object(gates, "parity_groups", return_value=[]), \
                    patch("gates.parity.parity_collision", return_value=[]), patch.object(gates, "parity_delivery", return_value=[]), \
                    patch("gates.parity.parity_delivery_gpu", return_value=[]):
                gates.gate_parity(SimpleNamespace(), Path("scratch"))
        self.assertEqual(record.call_args.args[:2], ("parity", True))

    def test_headless_parity_skips_only_graphical_delivery(self):
        import zipfile
        from contextlib import ExitStack

        phases = ("parity_refusals", "parity_export_run", "parity_extension_run", "parity_groups",
                  "parity_collision", "parity_delivery")
        with tempfile.TemporaryDirectory() as folder, ExitStack() as stack:
            archive = Path(folder) / "templates.tpz"
            with zipfile.ZipFile(archive, "w") as z:
                z.writestr("templates/version.txt", "1.2.stable\n")
            stack.enter_context(patch("rah_templates.inputs", return_value=(archive, "0" * 128)))
            record = stack.enter_context(patch.object(parity, "record"))
            gpu = stack.enter_context(patch.object(parity, "parity_delivery_gpu"))
            checks = [stack.enter_context(patch.object(parity, name, return_value=[])) for name in phases]
            with patch("builtins.print") as output:
                gates.gate_parity(SimpleNamespace(headless=True), Path(folder))
            self.assertIn("[SKIP] parity/gpu-delivery", output.call_args.args[0])
            for check in checks:
                check.assert_called_once()
            gate, ok, detail = record.call_args.args
            self.assertEqual((gate, ok), ("parity", True))
            self.assertIn("headless", detail)
            self.assertNotIn("S3TC", detail)

            checks[-1].return_value = ["cold rebuild failed"]
            gates.gate_parity(SimpleNamespace(headless=True), Path(folder))
            self.assertEqual(record.call_args.args, ("parity", False, "cold rebuild failed"))
            gpu.assert_not_called()


if __name__ == "__main__":
    unittest.main()
