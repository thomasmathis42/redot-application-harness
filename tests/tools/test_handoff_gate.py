"""Handoff gate fault injection without requiring editor binaries."""
import io
import itertools
import base64
import hashlib
import hmac
import json
import socket
import shutil
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_gates as gates
from test_rah_crashes import DOCS


class Scenario:
    def __init__(self, root, rah=False, fault=None):
        self.person = root / "person"
        self.person.mkdir()
        for name, data in {"main.tscn": b"original scene", "project.godot": b"original settings",
                           "handoff-delete.txt": b"handoff delete\n", "handoff-move.txt": b"handoff move\n",
                           "sidecar.uid": b"original sidecar"}.items():
            (self.person / name).write_bytes(data)
        self.workspace = root / "workspace"
        shutil.copytree(self.person, self.workspace)
        self.rah, self.fault = rah, fault
        self.origin = self.files(self.person)
        self.setting = "original"
        self.open = self.unsaved = self.mismatch = self.stopped = self.reverted = False
        self.applies = 0
        self.calls = []

    @staticmethod
    def files(root):
        return {p.name: p.read_bytes() for p in root.iterdir() if p.is_file()}

    @staticmethod
    def restore(root, contents):
        for path in root.iterdir():
            if path.is_file() and path.name not in contents:
                path.unlink()
        for name, data in contents.items():
            (root / name).write_bytes(data)

    def stop(self):
        self.stopped = True

    def bridge(self, endpoint, body=None, **kw):
        body = body or {}
        if kw.get("token"):
            return (200 if self.fault == "auth" else 401), {}
        if kw.get("origin"):
            return (200 if self.fault == "origin" else 403), {}
        data = {}
        if endpoint == "hello":
            data = {"version_info": {"major": 26}, "redot_version": "26.3", "bridge_version": "1",
                    "project_id": "fixture", "rah_build": self.rah}
            if self.rah:
                data["live"] = {"api": 1, "rah_version": "0.1.0-dev", "patch_series": "series"}
        elif endpoint == "test/get_setting":
            indexed = (self.fault == "apply_index" and self.applies > 0) or (self.fault == "revert_index" and self.reverted)
            data = {"value": self.setting, "root_project_indexed": indexed}
        elif endpoint == "test/open_scene":
            self.open = True
            if self.applies and self.fault != "reload":
                data = {"properties": {"Label": {"text": "handoff first"}}}
        elif endpoint == "test/close_scene":
            self.open = self.unsaved = False
        elif endpoint == "test/mark_unsaved":
            self.unsaved = True
        elif endpoint == "test/version_override":
            self.mismatch = body["version_info"]["major"] != 26
        return 200, data

    def call(self, name, args=None):
        self.calls.append(name)
        args = args or {}
        if name == "node_set_property":
            (self.workspace / "main.tscn").write_text(args["value"])
        elif name == "settings_set":
            (self.workspace / "project.godot").write_text(args["value"])
        elif name == "rah_test_write":
            if "text" not in args:
                raise AssertionError("test write requires text even for deletes")
            path = self.workspace / args["path"].removeprefix("res://")
            if args.get("delete"):
                path.unlink()
            else:
                path.write_text(args["text"])
        elif name == "handoff_status":
            return {"bridge": {"found": True, "compatible": True, "rah_build": self.rah},
                    "handoffs": [{"restore_id": "restore", "reverted": self.reverted}]}
        elif name == "handoff_prepare":
            current = self.files(self.workspace)
            rows = [{"path": p, "text_diff": "diff", "settings": [{"key": "application/config/description"}]}
                    for p in current.keys() | self.origin.keys() if current.get(p) != self.origin.get(p)]
            if self.fault == "diff":
                for row in rows:
                    row.pop("text_diff")
            if self.fault == "prepare_write":
                (self.person / "unrelated.txt").write_text("mutation")
            return {"changes": rows, "unsupported": ["export_presets.cfg"] if "export_presets.cfg" in current else []}
        elif name == "handoff_apply":
            reason = None
            status = "refused"
            if self.stopped:
                status = "bridge_unavailable"
            elif self.mismatch:
                status = "version_mismatch"
            elif "export_presets.cfg" in self.files(self.workspace):
                reason = "unsupported"
            elif self.files(self.person) != self.origin:
                reason = "conflict"
            elif self.open and (self.unsaved or not self.rah):
                reason = "unsaved" if self.rah else "open_scene"
            else:
                self.saved = self.files(self.person)
                self.saved_setting = self.setting
                self.restore(self.person, self.files(self.workspace))
                self.setting = "handoff setting"
                self.origin = self.files(self.person)
                self.applies += 1
                if self.fault == "apply_bytes":
                    (self.person / "sidecar.uid").write_text("changed")
                return {"status": "applied", "restore_id": "restore", "refused": []}
            if self.fault == "partial_" + (reason or status):
                (self.person / "unrelated.txt").write_text("mutation")
            return {"status": status, "refused": [{"reason": reason}] if reason else []}
        elif name == "handoff_revert":
            self.restore(self.person, self.saved)
            self.origin = self.saved
            self.setting = self.saved_setting
            self.reverted = True
            if self.fault == "revert_sidecar":
                (self.person / "sidecar.uid").write_text("corrupted")
            elif self.fault == "revert_created":
                (self.person / "handoff-created.txt").write_text("retained")
            elif self.fault == "revert_deleted":
                (self.person / "handoff-delete.txt").unlink()
            elif self.fault == "revert_setting":
                self.setting = "wrong"
        return {}


class HandoffTests(unittest.TestCase):
    def scenario(self, rah=False, fault=None):
        with tempfile.TemporaryDirectory() as folder:
            scenario = Scenario(Path(folder), rah, fault)
            gates.handoff_scenario(scenario.person, scenario.workspace, scenario.call,
                                   scenario.bridge, scenario.stop, rah)
            self.assertTrue(scenario.stopped)
            self.assertEqual(scenario.applies, 2)

    def test_both_editor_scenarios(self):
        self.scenario()
        self.scenario(True)

    def test_stray_project_file_fails_handoff(self):
        for step in ("apply", "revert"):
            with self.subTest(step=step), self.assertRaisesRegex(gates.HandoffFailure, step + " left project.godot"):
                self.scenario(fault=step + "_index")

    def test_stopped_editor_is_not_queried_for_live_settings(self):
        for rah in (False, True):
            with self.subTest(rah=rah), tempfile.TemporaryDirectory() as folder:
                scenario = Scenario(Path(folder), rah)
                original = scenario.bridge

                def bridge(*args, **kwargs):
                    if scenario.stopped:
                        raise ConnectionRefusedError("editor is stopped")
                    return original(*args, **kwargs)

                gates.handoff_scenario(scenario.person, scenario.workspace, scenario.call,
                                       bridge, scenario.stop, rah)
                self.assertTrue(scenario.stopped)

    def test_faults_fail_closed(self):
        for fault in ("auth", "origin", "diff", "prepare_write", "apply_bytes", "revert_sidecar",
                      "revert_created", "revert_deleted", "revert_setting", "partial_conflict",
                      "partial_open_scene", "partial_unsupported", "partial_version_mismatch",
                      "partial_bridge_unavailable"):
            with self.subTest(fault=fault), self.assertRaises(gates.HandoffFailure):
                self.scenario(fault=fault)
        for fault in ("reload", "partial_unsaved"):
            with self.subTest(fault=fault), self.assertRaises(gates.HandoffFailure):
                self.scenario(True, fault)

    def test_snapshot_excludes_only_root_cache(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / ".godot").mkdir()
            (root / ".godot/cache").write_text("ignored")
            (root / "nested/.godot").mkdir(parents=True)
            (root / "nested/.godot/file").write_text("included")
            (root / "sidecar.uid").write_bytes(b"before")
            before = gates.protocol_snapshot(root)
            self.assertEqual(set(before), {"sidecar.uid", "nested/.godot/file"})
            (root / "sidecar.uid").write_bytes(b"after!")
            self.assertNotEqual(gates.protocol_snapshot(root), before)

    def test_refusal_checks_snapshot_even_when_call_raises(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)

            def failed():
                (root / "partial.txt").write_text("partial")
                raise ValueError("private diagnostic")

            with self.assertRaisesRegex(gates.HandoffFailure, "refused operation changed"):
                gates.handoff_unchanged(root, failed, "refused")

    def test_http_proves_identity_before_auth(self):
        nonce = "a" * 64
        proof = hmac.new(b"secret", nonce.encode(), hashlib.sha256).hexdigest()
        first, second = Mock(), Mock()
        first.getresponse.return_value.status = second.getresponse.return_value.status = 200
        first.getresponse.return_value.read.return_value = json.dumps({"proof": proof}).encode()
        second.getresponse.return_value.read.return_value = b'{"ok":true}'
        with patch.object(gates.secrets, "token_hex", return_value=nonce), patch.object(
                gates.http.client, "HTTPConnection", side_effect=[first, second]) as factory:
            self.assertEqual(gates.handoff_http({"port": 1234, "token": "secret"}, "handoff/list"),
                             (200, {"ok": True}))
        self.assertEqual(factory.call_count, 2)
        for invocation in factory.call_args_list:
            self.assertEqual(invocation.args, ("127.0.0.1", 1234))
        hello = first.request.call_args.args
        self.assertEqual(hello[:2], ("POST", "/v1/hello"))
        self.assertEqual(json.loads(hello[2]), {"nonce": nonce})
        self.assertNotIn("Authorization", hello[3])
        self.assertEqual(second.request.call_args.args[3]["Authorization"], "Bearer secret")
        first.close.assert_called_once()
        second.close.assert_called_once()

    def test_bad_proof_never_sends_token(self):
        for proof in (None, "wrong", 42):
            connection = Mock()
            connection.getresponse.return_value.status = 200
            connection.getresponse.return_value.read.return_value = json.dumps({"proof": proof}).encode()
            with self.subTest(proof=proof), patch.object(gates.http.client, "HTTPConnection", return_value=connection), \
                    self.assertRaisesRegex(gates.HandoffFailure, "bridge proof failed"):
                gates.handoff_http({"port": 1234, "token": "secret"}, "handoff/apply")
            connection.request.assert_called_once()
            self.assertNotIn("Authorization", connection.request.call_args.args[3])
            connection.close.assert_called_once()

    def test_hello_uses_fresh_nonces(self):
        nonces = []
        def raw(bridge, endpoint, body, **kw):
            nonces.append(body["nonce"])
            self.assertNotIn("token", kw)
            return 200, {"proof": hmac.new(b"secret", body["nonce"].encode(), hashlib.sha256).hexdigest()}
        with patch.object(gates, "handoff_http_raw", side_effect=raw):
            for _ in range(2):
                gates.handoff_http({"token": "secret"}, "hello")
        self.assertEqual(len(set(nonces)), 2)
        self.assertTrue(all(len(nonce) == 64 for nonce in nonces))

    def test_live_settings_checked_even_when_refusal_raises(self):
        with tempfile.TemporaryDirectory() as folder:
            settings = {"value": "original"}
            def action():
                settings["value"] = "changed"
                raise ValueError("private")
            with self.assertRaisesRegex(gates.HandoffFailure, "changed live settings"):
                gates.handoff_unchanged(Path(folder), action, "refused", live=lambda: dict(settings))

    def test_refusal_setting_mutation_is_detected_in_original_scenario(self):
        with tempfile.TemporaryDirectory() as folder:
            scenario = Scenario(Path(folder))
            original = scenario.call
            def call(name, args=None):
                result = original(name, args)
                if result.get("status") == "refused":
                    scenario.setting = "wrong"
                return result
            with self.assertRaisesRegex(gates.HandoffFailure, "changed live settings"):
                gates.handoff_scenario(scenario.person, scenario.workspace, call, scenario.bridge, scenario.stop, False)

    def test_staging_multichunk_hash_offsets_and_empty_file(self):
        for data in (b"", bytes(range(256)) * 65537):
            chunks = []
            def rpc(endpoint, body):
                self.assertEqual(endpoint, "handoff/stage")
                decoded = base64.b64decode(body["data"], validate=True)
                self.assertLessEqual(len(decoded), 16 * 1024 * 1024)
                self.assertEqual(body["offset"], sum(map(len, chunks)))
                self.assertEqual(body["sha256"], hashlib.sha256(data).hexdigest())
                self.assertEqual(body["size"], len(data))
                chunks.append(decoded)
                received = sum(map(len, chunks))
                return {"received": received, "complete": received == len(data)}
            self.assertEqual(gates.handoff_stage(rpc, "gate", "res://binary.bin", data), hashlib.sha256(data).hexdigest())
            self.assertEqual(b"".join(chunks), data)
            self.assertEqual(len(chunks), 1 if not data else 2)

    def test_staging_rejects_wrong_acknowledgements(self):
        for answer in ({"received": 0, "complete": True}, {"received": 1, "complete": False}):
            with self.subTest(answer=answer), self.assertRaises(gates.HandoffFailure):
                gates.handoff_stage(lambda *_: answer, "gate", "res://file.bin", b"x")

    def test_fake_listener_checks_sandbox_and_restores_discovery(self):
        for leak in (False, True):
            with tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                project = root / "project"
                project.mkdir()
                discovery = root / "bridge.json"
                original = b'{"port":1,"token":"secret","pid":1}'
                discovery.write_bytes(original)
                def call(name):
                    bridge = json.loads(discovery.read_bytes())
                    gates.handoff_http_raw(bridge, "hello", {"nonce": "a" * 64},
                                           token="secret" if leak else None)
                    return {"status": "bridge_unavailable", "detail": "proof_failed"}
                if leak:
                    with self.assertRaisesRegex(gates.HandoffFailure, "received credentials"):
                        gates.handoff_fake_listener(project, discovery, call, lambda: {})
                else:
                    gates.handoff_fake_listener(project, discovery, call, lambda: {})
                self.assertEqual(discovery.read_bytes(), original)

    def test_header_auth_sends_no_body_and_requires_connection_close(self):
        peer = Mock()
        peer.__enter__ = Mock(return_value=peer)
        peer.__exit__ = Mock(return_value=False)
        peer.recv.side_effect = [b"HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\n\r\n", b""]
        with patch.object(gates.socket, "create_connection", return_value=peer):
            gates.handoff_header_auth({"port": 1234})
        sent = peer.sendall.call_args.args[0]
        self.assertTrue(sent.endswith(b"\r\n\r\n"))
        self.assertIn(b"Content-Length: 33554432", sent)
        self.assertNotIn(b"Authorization", sent)
        peer.recv.side_effect = socket.timeout()
        with patch.object(gates.socket, "create_connection", return_value=peer), self.assertRaises(socket.timeout):
            gates.handoff_header_auth({"port": 1234})

    def test_restored_sidecar_probe_checks_refusal_backup_and_recovery(self):
        for fault in (None, "accepted", "reason", "detail", "path", "sidecar", "unrelated",
                      "force_status", "backup", "hash", "warning", "asset", "recovery"):
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                project, store = root / "project", root / "restore"
                project.mkdir()
                (project / "unrelated.bin").write_bytes(b"original\x00\xff")
                (project / ".godot").mkdir()
                seen = set()
                state = {}

                def rpc(endpoint, body):
                    if endpoint == "handoff/stage":
                        state["staged"] = base64.b64decode(body["data"])
                        return {"received": body["size"], "complete": True}
                    if endpoint == "handoff/apply":
                        if body["handoff_id"].startswith("gate-clean-"):
                            for row in body["changes"]:
                                target = project / row["path"].removeprefix("res://")
                                self.assertEqual(row["op"], "delete")
                                self.assertEqual(row["origin_sha256"], hashlib.sha256(target.read_bytes()).hexdigest())
                                target.unlink()
                            return {"status": "applied"}
                        row = body["changes"][0]
                        state.update(op=row["op"], original=Scenario.files(project),
                                     asset=row.get("from", row["path"]).removeprefix("res://"))
                        target = project / row["path"].removeprefix("res://")
                        if row["op"] == "delete":
                            target.unlink()
                        else:
                            target.write_bytes(state["staged"])
                            if row["op"] == "move":
                                (project / state["asset"]).unlink()
                        return {"status": "applied", "restore_id": "applied"}
                    self.assertEqual(endpoint, "handoff/revert")
                    if body["restore_id"] == "pre":
                        Scenario.restore(project, state["personal"])
                        if fault == "recovery":
                            (project / state["side"]).write_bytes(b"lost")
                        return {"status": "reverted"}
                    side = next(p for p in project.iterdir() if p.name.startswith(state["asset"] + "."))
                    path = "res://" + side.name
                    seen.add((state["op"], side.suffix, Path(state["asset"]).suffix))
                    if not body.get("force"):
                        row = {"reason": "conflict", "detail": "sidecar_changed", "path": path}
                        if fault in row:
                            row[fault] = "wrong"
                        if fault in ("sidecar", "unrelated"):
                            (side if fault == "sidecar" else project / "unrelated.bin").write_bytes(b"lost")
                        (project / ".godot/cache").write_bytes(b"ignored")
                        return {"status": "reverted" if fault == "accepted" else "refused", "refused": [row]}
                    state.update(personal=Scenario.files(project), side=side.name)
                    saved = store / "pre/files" / side.name
                    saved.parent.mkdir(parents=True, exist_ok=True)
                    saved.write_bytes(b"lost" if fault == "backup" else side.read_bytes())
                    manifest = {"files": [{"path": path, "before_sha256":
                                "wrong" if fault == "hash" else hashlib.sha256(side.read_bytes()).hexdigest()}]}
                    (store / "pre/manifest.json").write_text(json.dumps(manifest))
                    Scenario.restore(project, state["original"])
                    if fault == "asset":
                        (project / state["asset"]).write_bytes(b"lost")
                    return {"status": "failed" if fault == "force_status" else "reverted",
                            "pre_revert_restore_id": "pre", "warnings": [] if fault == "warning" else
                            [{"code": "sidecar_changed", "path": path}]}

                if fault:
                    with self.assertRaises(gates.HandoffFailure):
                        gates.handoff_restored_sidecars(project, rpc, {}, store)
                else:
                    gates.handoff_restored_sidecars(project, rpc, {}, store)
                    self.assertEqual(seen, {(op, suffix, ".txt") for op in ("delete", "move", "change")
                                           for suffix in (".import", ".uid")}
                                     | {(op, ".import", ".png") for op in ("delete", "move")})
                    self.assertEqual(Scenario.files(project), {"unrelated.bin": b"original\x00\xff"})

    def test_sidecar_action_probe_checks_both_actions_and_full_snapshot(self):
        for fault in (None, "accepted", "detail", "path", "asset", "expected_path", "sidecar", "unrelated"):
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                (root / "unrelated.bin").write_bytes(b"original\x00\xff")
                (root / ".godot").mkdir()
                seen = set()

                def rpc(endpoint, body):
                    if endpoint == "handoff/stage":
                        return {"received": body["size"], "complete": True}
                    if endpoint == "handoff/abort":
                        return {"aborted": True}
                    asset, side, extra = body["changes"]
                    source = asset.get("from", asset["path"])
                    side_path = side.get("from", side["path"])
                    suffix = ".uid" if side_path.endswith(".uid") else ".import"
                    seen.add((endpoint, asset["op"], side["op"], suffix))
                    self.assertEqual(extra["op"], "add")
                    if side["op"] in ("change", "add"):
                        self.assertIn("new_sha256", side)
                    row = {"reason": "invalid", "detail": "sidecar_action", "path": side_path,
                           "asset": source, "expected_path": asset["path"] + suffix}
                    if fault in row:
                        row[fault] = "wrong"
                    if fault == "sidecar":
                        (root / side_path.removeprefix("res://")).write_bytes(b"lost")
                    if fault == "unrelated":
                        (root / "unrelated.bin").write_bytes(b"lost")
                    (root / ".godot/cache").write_bytes(b"ignored")
                    return {"status": "applied" if fault == "accepted" else "refused", "refused": [row]}

                if fault:
                    with self.assertRaises(gates.HandoffFailure):
                        gates.handoff_sidecar_actions(root, rpc, {})
                else:
                    gates.handoff_sidecar_actions(root, rpc, {})
                    self.assertEqual(seen, {(endpoint, op, side_op, suffix)
                                          for endpoint in ("handoff/check", "handoff/apply")
                                          for op in ("delete", "move")
                                          for side_op in ("change", "add", "delete", "move")
                                          for suffix in (".uid", ".import")
                                          if not op == side_op == "delete"})
                    self.assertEqual(gates.protocol_snapshot(root),
                                     {"unrelated.bin": hashlib.sha256(b"original\x00\xff").hexdigest()})

    def test_new_hook_contract_is_centralized(self):
        rpc = Mock(return_value={"unsaved": True})
        hooks = gates.HandoffTestHooks(rpc)
        path = "res://resource.tres"
        hooks.open_resource(path)
        hooks.mark_resource_unsaved(path)
        self.assertEqual(hooks.is_resource_unsaved(path), {"unsaved": True})
        hooks.close_resource(path)
        hooks.edit_after_write(path, "late", "file")
        hooks.delay_apply(35000)
        self.assertEqual([(c.args[0], c.args[1]) for c in rpc.call_args_list], [
            ("test/open_resource", {"path": path}),
            ("test/mark_resource_unsaved", {"path": path}),
            ("test/is_resource_unsaved", {"path": path}),
            ("test/close_resource", {"path": path}),
            ("test/edit_after_write", {"path": path, "text": "late", "kind": "file"}),
            ("test/delay_apply", {"milliseconds": 35000}),
        ])

    def test_missing_bridge_starts_nothing(self):
        with tempfile.TemporaryDirectory() as folder, patch.object(gates, "REPO", Path(folder)), \
                patch.object(gates, "record") as record, patch.object(gates, "ProcessJob") as job:
            gates.gate_handoff(SimpleNamespace(work=Path(folder)), Path(folder))
            record.assert_called_once_with("handoff", False, "bridge add-on missing")
            job.assert_not_called()

    def test_round_three_hooks_use_owner_contract(self):
        rpc = Mock(return_value={"armed": True})
        hooks = gates.HandoffTestHooks(rpc)
        for step in ("temp", "aside", "place"):
            hooks.fail_next_write(step, 2)
        hooks.crash_after_actions(1)
        hooks.delete_restore_copy("point", "res://before.txt")
        hooks.delay_apply(45000, "scan")
        hooks.delay_apply(35000, "respond")
        hooks.edit_after_write("res://main.tscn", kind="scene")
        hooks.quit()
        self.assertEqual([c.args for c in rpc.call_args_list], [
            ("test/fail_next_write", {"step": step, "nth": 2}) for step in ("temp", "aside", "place")
        ] + [
            ("test/crash_after_actions", {"count": 1}),
            ("test/delete_restore_copy", {"restore_id": "point", "path": "res://before.txt"}),
            ("test/delay_apply", {"milliseconds": 45000, "phase": "scan"}),
            ("test/delay_apply", {"milliseconds": 35000, "phase": "respond"}),
            ("test/edit_after_write", {"path": "res://main.tscn", "kind": "scene"}),
            ("test/quit", {}),
        ])

    def test_place_sampler_detects_temporary_missing_target(self):
        with tempfile.TemporaryDirectory() as folder:
            target = Path(folder) / "target.txt"
            target.write_bytes(b"original")

            def fault():
                target.unlink()
                # Give the sampler an observation window, then restore exact bytes.
                threading.Event().wait(0.03)
                target.write_bytes(b"original")
                return {"status": "failed"}

            with self.assertRaisesRegex(gates.HandoffFailure, "target was missing"):
                gates.handoff_sample_present(target, fault)
            self.assertEqual(target.read_bytes(), b"original")
            self.assertEqual(gates.handoff_sample_present(target, lambda: 42), 42)

    def test_place_sampler_preserves_action_failure_and_stops(self):
        with tempfile.TemporaryDirectory() as folder:
            target = Path(folder) / "target.txt"
            target.write_bytes(b"original")
            with self.assertRaisesRegex(ValueError, "action failed"):
                gates.handoff_sample_present(target, Mock(side_effect=ValueError("action failed")))

    def test_partial_recovery_allows_only_planned_before_or_after_bytes(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "first.txt").write_bytes(b"before")
            (root / "second.txt").write_bytes(b"before")
            (root / "unrelated.txt").write_bytes(b"untouched")
            before = gates.protocol_snapshot(root)
            (root / "first.txt").write_bytes(b"after")
            (root / "second.txt").write_bytes(b"after")
            after = gates.protocol_snapshot(root)
            (root / "first.txt").write_bytes(b"before")
            gates.handoff_partial_snapshot(root, before, after, {"first.txt", "second.txt"})
            for name, value in (("unrelated.txt", b"changed"), ("second.txt", b"corrupt"), ("extra.txt", b"new")):
                with self.subTest(name=name):
                    target = root / name
                    old = target.read_bytes() if target.exists() else None
                    target.write_bytes(value)
                    with self.assertRaisesRegex(gates.HandoffFailure, "unrelated project files"):
                        gates.handoff_partial_snapshot(root, before, after, {"first.txt", "second.txt"})
                    if old is None:
                        target.unlink()
                    else:
                        target.write_bytes(old)
            (root / "second.txt").unlink()
            with self.assertRaises(gates.HandoffFailure):
                gates.handoff_partial_snapshot(root, before, after, {"first.txt", "second.txt"})

    def test_restart_discovery_skips_previous_pid(self):
        old = {"pid": 1, "port": 1234, "token": "a" * 64}
        new = {**old, "pid": 2, "port": 2345}
        with patch.object(Path, "read_text", side_effect=[json.dumps(old), json.dumps(new)]), \
                patch.object(gates.time, "sleep"):
            self.assertEqual(gates.handoff_wait_bridge(Path("bridge.json"),
                SimpleNamespace(poll=lambda: None), previous_pid=1), new)

    def test_finishing_retains_pending_until_final_warning_result(self):
        pending = {"status": "finishing", "handoff_id": "scan"}
        final = {"status": "applied_with_warnings", "handoff_id": "scan", "restore_id": "point",
                 "warnings": [{"code": "overwritten_during_apply"}]}
        rpc = Mock(return_value={"restore_points": [{"handoff_id": "scan", "state": "finishing"}]})
        for fault in (None, "early", "warnings", "identity", "stuck"):
            expected = dict(final)
            if fault == "warnings":
                expected["warnings"] = []
            if fault == "identity":
                expected["handoff_id"] = "other"
            replies = [{"reconciliation": pending}, {"reconciliation": expected}]
            if fault == "early":
                replies[0] = {"reconciliation": final}
            call = Mock(side_effect=replies)
            with self.subTest(fault=fault), patch.object(gates.time, "sleep"):
                if fault:
                    with self.assertRaises(gates.HandoffFailure):
                        gates.handoff_finish_pending(call, rpc, pending, timeout=0 if fault == "stuck" else 90)
                else:
                    self.assertEqual(gates.handoff_finish_pending(call, rpc, pending), final)
                    self.assertEqual(call.call_count, 2)
        with self.assertRaisesRegex(gates.HandoffFailure, "remain finishing"):
            gates.handoff_finish_pending(Mock(), rpc, final)
        with self.assertRaisesRegex(gates.HandoffFailure, "point absent"):
            gates.handoff_finish_pending(Mock(), Mock(return_value={"restore_points": []}), pending)

    def test_pending_probe_clears_unknown_and_restores_discovery(self):
        for fault in (None, "stuck", "mutation"):
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as folder:
                project = Path(folder) / "project"
                project.mkdir()
                discovery = Path(folder) / "bridge.json"
                original = b'{"port":1,"token":"secret","pid":1}'
                discovery.write_bytes(original)
                statuses = 0

                def call(name):
                    nonlocal statuses
                    if name == "handoff_apply":
                        connection = gates.http.client.HTTPConnection("127.0.0.1", json.loads(discovery.read_bytes())["port"])
                        try:
                            connection.request("POST", "/v1/handoff/apply", "{}")
                            with self.assertRaises(gates.http.client.RemoteDisconnected):
                                connection.getresponse()
                        finally:
                            connection.close()
                        return {"status": "unknown_outcome"}
                    statuses += 1
                    if fault == "mutation":
                        (project / "bad.txt").write_bytes(b"bad")
                    return {"reconciliation": {"status": "unknown_outcome" if fault == "stuck" or statuses < 5 else "not_applied",
                                                "handoff_id": "probe"}} if statuses <= 5 else {}

                age = gates.handoff_pending_age
                with patch.object(gates, "handoff_pending_age", side_effect=lambda *a, **kw:
                                  age(*a, **kw, grace=0, timeout=0 if fault == "stuck" else 1)):
                    if fault:
                        with self.assertRaises(gates.HandoffFailure):
                            gates.handoff_pending_probe(project, discovery, call, lambda: {})
                    else:
                        gates.handoff_pending_probe(project, discovery, call, lambda: {})
                        self.assertEqual(statuses, 6)
                self.assertEqual(discovery.read_bytes(), original)

    def test_http_rejection_is_not_applied_and_leaves_no_pending(self):
        for status in (401, 413, 503):
            with self.subTest(status=status), tempfile.TemporaryDirectory() as folder:
                project = Path(folder) / "project"
                project.mkdir()
                discovery = Path(folder) / "bridge.json"
                original = b'{"port":1,"token":"secret","pid":1}'
                discovery.write_bytes(original)

                def call(name):
                    if name == "handoff_status":
                        return {}
                    connection = gates.http.client.HTTPConnection("127.0.0.1", json.loads(discovery.read_bytes())["port"])
                    try:
                        connection.request("POST", "/v1/handoff/apply", "{}")
                        response = connection.getresponse()
                        self.assertEqual(response.status, status)
                        self.assertEqual(response.read(), b"")
                    finally:
                        connection.close()
                    return {"status": "not_applied", "http_status": status}

                gates.handoff_pending_probe(project, discovery, call, lambda: {}, http_status=status)
                self.assertEqual(discovery.read_bytes(), original)

    def test_second_editor_stays_off_and_first_survives_its_exit(self):
        warning = "another editor already runs the RAH bridge for this project; handoff can't see unsaved edits in this editor"
        for fault in (None, "listener", "warning", "discovery", "project", "first"):
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                project = root / "project"
                project.mkdir()
                discovery = root / "bridge.json"
                discovery.write_bytes(b"original")
                text = "WARNING: " + warning + "\n"
                if fault == "listener":
                    text += "RAH bridge: listening\n"
                if fault == "warning":
                    text += "WARNING: unexpected\n"
                process = Mock(returncode=0, stdout=io.BytesIO(text.encode()))
                process.poll.side_effect = [None, 0, 0]
                job = Mock()
                job.start.return_value = process

                def rpc(*args):
                    if fault == "discovery":
                        discovery.write_bytes(b"replacement")
                    if fault == "project":
                        (project / "unrelated.txt").write_bytes(b"mutation")
                    return {"ready": fault != "first"}

                with patch.object(gates, "ProcessJob", return_value=job), \
                        patch.object(gates, "handoff_bridge_file", return_value=discovery), \
                        patch.object(gates.time, "sleep"):
                    if fault:
                        with self.assertRaises(gates.HandoffFailure):
                            gates.handoff_second_person(Path("editor"), project, {}, "rah", rpc)
                    else:
                        gates.handoff_second_person(Path("editor"), project, {}, "rah", rpc)
                job.close.assert_called_once()
                process.wait.assert_called_once_with(timeout=10)
                self.assertTrue(process.stdout.closed)
                command = job.start.call_args.args[0]
                self.assertNotIn("-d", command)
                self.assertIn("--quit-after", command)
                self.assertEqual(command[command.index("--audio-driver") + 1], "Dummy")

    def test_lost_refusal_requires_recorded_outcome_without_restore_point(self):
        for fault in (False, True):
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as folder:
                project = Path(folder) / "project"
                project.mkdir()
                discovery = Path(folder) / "bridge.json"
                original = b'{"port":1,"token":"secret","pid":1}'
                discovery.write_bytes(original)

                def call(name):
                    if name == "handoff_status":
                        return {}
                    connection = gates.http.client.HTTPConnection("127.0.0.1", json.loads(discovery.read_bytes())["port"])
                    try:
                        connection.request("POST", "/v1/handoff/apply", "{}")
                        with self.assertRaises(gates.http.client.RemoteDisconnected):
                            connection.getresponse()
                    finally:
                        connection.close()
                    return {"status": "refused", "handoff_id": "refusal", "refused": [{"reason": "conflict"}]}

                points = [] if fault else [{"handoff_id": "refusal", "state": "refused", "restore_id": None}]
                with patch.object(gates, "handoff_http_raw", return_value=(200, {"status": "refused"})) as raw, \
                        patch.object(gates, "handoff_http", return_value=(200, {"restore_points": points})):
                    if fault:
                        with self.assertRaisesRegex(gates.HandoffFailure, "outcome not recorded"):
                            gates.handoff_pending_probe(project, discovery, call, lambda: {}, accepted_refusal=True)
                    else:
                        gates.handoff_pending_probe(project, discovery, call, lambda: {}, accepted_refusal=True)
                    raw.assert_called_once_with(json.loads(original), "handoff/apply", {}, token="secret")
                self.assertEqual(discovery.read_bytes(), original)

    def test_discovery_is_bounded_on_editor_exit(self):
        with self.assertRaisesRegex(gates.HandoffFailure, "editor exited"):
            gates.handoff_wait_bridge(Path("unused"), SimpleNamespace(poll=lambda: 1))

    def test_watchdog_terminates_job(self):
        job = SimpleNamespace(handle=123, api=Mock())
        timer, expired = gates.handoff_watchdog(job, 0.01)
        timer.join(timeout=1)
        self.assertTrue(expired.is_set())
        job.api.TerminateJobObject.assert_called_once_with(123, 1)

    def case_failure(self, *, client_error=False, warning=False, exit_av=False):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            repo = root / "repo"
            addon = repo / "bridge/addons/rah_bridge"
            addon.mkdir(parents=True)
            (addon / "plugin.cfg").write_text("fixture")
            (addon / "plugin.gd").write_text("\t\t\tget_tree().quit.call_deferred()\n")
            project = root / "fixture"
            project.mkdir()
            (project / "project.godot").write_text("config_version=5\n")
            person = Mock()
            person.poll.return_value = None
            person.wait.return_value = 0xc0000005 if exit_av else 0
            person.stdout = io.BytesIO(b"WARNING: unexpected diagnostic\n" if warning else
                                     ("RAH gate quit acknowledged\n" + DOCS).encode() if exit_av else b"")
            job = Mock()
            job.start.return_value = person
            client = Mock()
            client.request.return_value = {"result": {"tools": []}}
            client.close.return_value = 0
            continued, notes = [], []
            def scenario(*args):
                args[4]()
                continued.append(True)
            if exit_av:
                workspace = root / "stock-sandbox/project"
                workspace.mkdir(parents=True)
                client.request.side_effect = [
                    {"result": {"tools": [{"name": name} for name in (
                        "handoff_prepare", "handoff_apply", "handoff_revert", "handoff_status",
                        "settings_set", "node_set_property", "rah_test_write", "host_info")]}},
                    {"result": {"structuredContent": {"ready": True, "project": {"path": str(workspace)}}}},
                ]
            with patch.object(gates, "REPO", repo), patch.object(gates, "fresh_fixture", return_value=project), \
                    patch.object(gates, "run_bounded", return_value=(0, "26.3")), \
                    patch.object(gates, "ProcessJob", return_value=job), \
                    patch.object(gates, "handoff_watchdog", side_effect=lambda *_: (Mock(), threading.Event())), \
                    patch.object(gates, "handoff_wait_bridge", return_value={}), \
                    patch.object(gates, "handoff_wait_ready"), \
                    patch.object(gates, "handoff_http", return_value=(200, {"quitting": True})) as http, \
                    patch.object(gates.time, "sleep"), patch.object(gates, "initialize"), \
                    patch.object(gates, "handoff_scenario", side_effect=scenario), \
                    patch.object(gates, "load_known_warnings", return_value=[]), \
                    patch.object(gates, "start_client", return_value=client) as start:
                if client_error:
                    start.side_effect = RuntimeError("private diagnostic must not escape")
                result = gates.handoff_case(SimpleNamespace(work=root), root, "stock", notes)
                if exit_av:
                    self.assertEqual(continued, [True])
                    self.assertEqual(notes, [])
                env = job.start.call_args.kwargs["env"]
                self.assertEqual(start.call_args.kwargs["env_overlay"], {**env, "RAH_TEST_TOOLS": "1"})
                self.assertEqual(env["RAH_BRIDGE_TEST"], "1")
                command = job.start.call_args.args[0]
                self.assertIn("--headless", command)
                self.assertIn("--editor", command)
                self.assertEqual(command[command.index("--audio-driver") + 1], "Dummy")
                self.assertNotIn("-d", command)
                http.assert_called_once_with({}, "test/quit", {})
            job.close.assert_called_once()
            person.wait.assert_called_once()
            self.assertTrue(person.stdout.closed)
            if not client_error:
                client.close.assert_called_once()
            return result

    def test_stock_exit_av_continues_scenario(self):
        self.assertEqual(self.case_failure(exit_av=True), [])

    def test_missing_tools_closes_both_processes(self):
        self.assertEqual(self.case_failure(), ["required handoff tools missing"])

    def test_launcher_start_failure_closes_person_and_redacts_exception(self):
        self.assertEqual(self.case_failure(client_error=True), ["handoff operation failed"])

    def test_person_log_failure_is_sanitized(self):
        self.assertIn("person editor logged unexplained errors or warnings", self.case_failure(warning=True))

    def test_stock_exit_warning_exemptions_do_not_apply_to_rah(self):
        lines = [
            'WARNING: 2 RIDs of type "Canvas" were leaked.',
            'WARNING: 29 RIDs of type "CanvasItem" were leaked.',
            "ERROR: 2 RID allocations of type 'struct RendererViewport::Viewport' were leaked at exit.",
            "ERROR: 15 RID allocations of type 'struct RendererDummy::TextureStorage::DummyTexture * __ptr64' were leaked at exit.",
            "ERROR: 100 RID allocations of type 'struct TextServerAdvanced::ShapedTextDataAdvanced * __ptr64' were leaked at exit.",
            "ERROR: 1 RID allocations of type 'struct TextServerAdvanced::FontAdvanced * __ptr64' were leaked at exit.",
            "WARNING: ObjectDB instances leaked at exit (run with --verbose for details).",
        ]
        self.assertEqual(gates.problem_lines("\n".join(lines), stock=True), [])
        self.assertEqual(gates.problem_lines("\n".join(lines)), lines)
        for line in ("ERROR: unrelated failure", 'WARNING: 1 RIDs of type "Other" were leaked.',
                     lines[0] + " extra diagnostic", "ERROR: BUG: File queued for import, but can't be imported, importer for type '' not found."):
            self.assertEqual(gates.problem_lines(line, stock=True), [line])

    def test_lock_collision_retries_once_and_still_runs_both_flavors(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            with patch.object(Path, "is_file", return_value=True), patch.object(gates, "record") as record, \
                    patch.object(gates.time, "sleep"), patch.object(gates, "handoff_case",
                        side_effect=[["handoff files locked"], ["handoff files locked"], []]) as case:
                gates.gate_handoff(SimpleNamespace(work=root), root)
            self.assertEqual(case.call_count, 3)
            self.assertEqual([call.args[2] for call in case.call_args_list], ["stock", "stock", "rah"])
            self.assertFalse(record.call_args_list[0].args[1])
            self.assertTrue(record.call_args_list[1].args[1])

    def test_lock_retry_cannot_erase_a_shutdown_failure(self):
        failures = ["handoff files locked", "launcher shutdown failed"]
        with patch.object(Path, "is_file", return_value=True), patch.object(gates, "record") as record, \
                patch.object(gates.time, "sleep"), patch.object(gates, "handoff_case", side_effect=[failures, [], []]) as case:
            gates.gate_handoff(SimpleNamespace(work=Path("work")), Path("tmp"))
        self.assertEqual([call.args[2] for call in case.call_args_list], ["stock", "rah"])
        self.assertEqual(record.call_args_list[0].args, ("handoff-stock", False, "; ".join(failures)))

    def test_only_acknowledged_stock_shutdown_allows_known_leaks(self):
        leak = 'WARNING: 2 RIDs of type "Canvas" were leaked.\n'
        before = leak + "RAH gate quit acknowledged\n"
        text = before + leak + "ERROR: unrelated failure\n"
        for flavor, ack, end in (("stock", True, len(before)), ("stock", False, len(before)),
                                 ("stock", True, None), ("rah", True, len(before))):
            with self.subTest(flavor=flavor, ack=ack, end=end):
                output = gates.handoff_exit_output(0, flavor, ack, text, end, [])
                allowed = flavor == "stock" and ack and end is not None
                self.assertEqual(gates.problem_lines(output),
                                 [leak.strip()] * (1 if allowed else 2) + ["ERROR: unrelated failure"])

    def test_unknown_crash_keeps_unexpected_errors_but_not_known_exit_leaks(self):
        from gates.handoff import handoff_finish_person

        for extra in ("", "ERROR: unrelated failure\n"):
            with self.subTest(extra=extra):
                notes = []
                output = ["earlier session\n", "RAH gate quit acknowledged\n",
                          'WARNING: 2 RIDs of type "Canvas" were leaked.\n', extra,
                          DOCS.replace("DocTools", "Unknown")]
                with self.assertRaisesRegex(gates.HandoffFailure, "person editor crash unknown:"):
                    handoff_finish_person(output, 1, 0xc0000005, "stock", True, notes, "handoff")
                self.assertEqual(notes, ["unknown"])
                self.assertEqual(gates.problem_lines("".join(output)), extra.splitlines())

    def test_round_four_hooks_use_exact_owner_shapes(self):
        rpc = Mock(return_value={"armed": True})
        hooks = gates.HandoffTestHooks(rpc)
        hooks.write_before_replace("res://target.txt", "concurrent")
        hooks.corrupt_next_write(2)
        hooks.drop_response("apply")
        hooks.drop_response("revert")
        hooks.reenable_plugin()
        hooks.fail_outcome_store()
        self.assertEqual([c.args for c in rpc.call_args_list], [
            ("test/write_before_replace", {"path": "res://target.txt", "text": "concurrent"}),
            ("test/corrupt_next_write", {"nth": 2}),
            ("test/drop_response", {"endpoint": "apply"}),
            ("test/drop_response", {"endpoint": "revert"}),
            ("test/reenable_plugin", {}),
            ("test/fail_outcome_store", {}),
        ])

    def test_exit_exception_requires_stock_access_violation_after_acknowledgement(self):
        for code in (0xc0000005, -1073741819, 1, 0xc0000409, None, 0):
            for flavor in ("stock", "rah"):
                for acknowledged in (False, True):
                    with self.subTest(code=code, flavor=flavor, acknowledged=acknowledged):
                        e21 = flavor == "stock" and acknowledged and code in (0xc0000005, -1073741819)
                        if code == 0 or e21:
                            self.assertEqual(gates.handoff_check_exit(code, flavor, acknowledged), e21)
                        else:
                            with self.assertRaises(gates.HandoffFailure):
                                gates.handoff_check_exit(code, flavor, acknowledged)

    def test_quit_requires_response_acknowledgement(self):
        for reply in ((200, {"quitting": True}), (200, {}), (500, {"quitting": True}),
                      gates.http.client.RemoteDisconnected()):
            proc = Mock()
            proc.wait.return_value = 0xc0000005
            with self.subTest(reply=reply), patch.object(gates, "handoff_http") as http:
                if isinstance(reply, Exception):
                    http.side_effect = reply
                else:
                    http.return_value = reply
                if reply == (200, {"quitting": True}):
                    self.assertEqual(gates.handoff_request_quit({}, proc), (0xc0000005, True))
                    proc.wait.assert_called_once_with(timeout=30)
                else:
                    with self.assertRaises((gates.HandoffFailure, gates.http.client.RemoteDisconnected)):
                        gates.handoff_request_quit({}, proc)
                    proc.wait.assert_not_called()

    def test_quit_log_boundary_preserves_buffered_lines_and_previous_processes(self):
        for newline in ("\n", "\r\n"):
            previous = "RAH gate quit acknowledged" + newline + "WARNING: previous process" + newline
            current = "WARNING: buffered before quit" + newline + "RAH gate quit acknowledged" + newline
            text = previous + current + DOCS.replace("\n", newline)
            end = gates.handoff_helper_quit_end(text)
            self.assertEqual(gates.handoff_exit_output(0xc0000005, "stock", True, text, end, []),
                             previous + current)
        self.assertIsNone(gates.handoff_helper_quit_end("WARNING: no acknowledgement\n"))
        with self.assertRaises(gates.HandoffFailure):
            gates.handoff_exit_output(0xc0000005, "stock", True, "", None, [])

    def test_exit_log_boundary_only_applies_to_acknowledged_stock_av(self):
        before = 'WARNING: unexpected before quit\n'
        after = DOCS
        for flavor, code, ack in (("stock", 0xc0000005, True), ("stock", 0, True),
                                  ("rah", 0, True), ("stock", 0xc0000005, False),
                                  ("rah", 0xc0000005, True), ("stock", 1, True)):
            notes = []
            with self.subTest(flavor=flavor, code=code, ack=ack):
                if code and (flavor != "stock" or not ack or code != 0xc0000005):
                    with self.assertRaises(gates.HandoffFailure):
                        gates.handoff_exit_output(code, flavor, ack, before + after, len(before), notes)
                    self.assertEqual(notes, [])
                else:
                    text = gates.handoff_exit_output(code, flavor, ack, before + after, len(before), notes)
                    self.assertEqual(text, before if code else before + after)
                    self.assertIn(before.strip(), gates.problem_lines(text, stock=flavor == "stock"))
                    self.assertEqual(notes, [])
        known = 'WARNING: ObjectDB instances leaked at exit (run with --verbose for details).\n'
        self.assertEqual(gates.problem_lines(gates.handoff_exit_output(
            0xc0000005, "stock", True, known + after, len(known), []), stock=True), [])

    def test_stock_notes_do_not_retry_or_hide_other_failures(self):
        for problems in ([], ["unrelated failure"]):
            def case(cfg, tmp, flavor, notes):
                if flavor == "stock":
                    notes.extend(["E21", "E21"])
                    return problems
                return []
            with tempfile.TemporaryDirectory() as folder, \
                    patch.object(Path, "is_file", return_value=True), patch.object(gates, "record") as record, \
                    patch.object(gates, "handoff_case", side_effect=case) as run, patch("builtins.print") as output:
                gates.gate_handoff(SimpleNamespace(work=Path(folder)), Path(folder))
                self.assertEqual([c.args[2] for c in run.call_args_list], ["stock", "rah"])
                self.assertEqual(record.call_args_list[0].args[1], not problems)
                notes = [c.args[0] for c in output.call_args_list if "[NOTE]" in c.args[0]]
                self.assertEqual(notes, [])
                self.assertFalse(any("[RETRY]" in c.args[0] for c in output.call_args_list))

    def test_pending_age_rejects_young_and_busy_clear_and_snapshot_mutation(self):
        for fault in (None, "young", "grace", "busy", "unready", "mutation", "identity", "stuck"):
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                (root / "kept.uid").write_bytes(b"original")
                pending = {"status": "unknown_outcome", "handoff_id": "probe"}
                final = {"status": "not_applied", "handoff_id": "probe"}
                replies = [dict(pending), dict(pending), dict(pending), dict(pending), dict(final)]
                if fault == "young":
                    replies[0] = final
                if fault == "grace":
                    replies[1] = final
                if fault == "busy":
                    replies[2] = final
                if fault == "unready":
                    replies[3] = final
                if fault == "identity":
                    replies[4]["handoff_id"] = "different"
                count = 0
                def call(_):
                    nonlocal count
                    if fault == "mutation":
                        (root / "kept.uid").write_bytes(b"changed")
                    reply = replies[min(count, 4)]
                    count += 1
                    return {"reconciliation": reply}
                busy = Mock()
                if fault:
                    with self.assertRaises(gates.HandoffFailure):
                        gates.handoff_pending_age(root, call, lambda: {}, grace=0,
                                                  timeout=0 if fault == "stuck" else 1, set_busy=busy)
                else:
                    gates.handoff_pending_age(root, call, lambda: {}, grace=0, timeout=1, set_busy=busy)
                    self.assertEqual([c.args for c in busy.call_args_list], [(True,), (False,)])

    def test_slow_sender_requires_deadline_close_and_preserves_snapshot(self):
        for fault in (None, "early", "late", "mutation"):
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                peer = Mock()
                peer.__enter__ = Mock(return_value=peer)
                peer.__exit__ = Mock(return_value=False)
                ticks = [0.0]
                reads = [0]
                def receive(_):
                    reads[0] += 1
                    ticks[0] += 0.5
                    if fault == "mutation":
                        (root / "extra.txt").write_bytes(b"bad")
                    if fault == "early" or (ticks[0] >= 60 and fault != "late"):
                        return b""
                    raise socket.timeout()
                peer.recv.side_effect = receive
                with patch.object(gates.socket, "create_connection", return_value=peer), \
                        patch.object(gates, "handoff_http", return_value=(200, {})) as proof, \
                        patch.object(gates.time, "monotonic", side_effect=lambda: ticks[0]):
                    if fault:
                        with self.assertRaises(gates.HandoffFailure):
                            gates.handoff_slow_sender(root, {"port": 1234, "token": "secret"})
                    else:
                        gates.handoff_slow_sender(root, {"port": 1234, "token": "secret"})
                        self.assertGreater(reads[0], 100)
                proof.assert_called_once_with({"port": 1234, "token": "secret"}, "hello")
                peer.setsockopt.assert_called_once_with(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                self.assertIn(b"Authorization", peer.sendall.call_args_list[0].args[0])

    def test_simultaneous_start_uses_barrier_and_editor_child_identity(self):
        warning = "another editor already runs the RAH bridge for this project; handoff can't see unsaved edits in this editor"
        for fault in (None, "two_listeners", "lock_owner", "project", "extra_discovery", "warning"):
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                source = root / "source"
                source.mkdir()
                (source / "project.godot").write_text("fixture")
                target = root / "run"
                jobs = [Mock(), Mock()]
                processes = [Mock(pid=101), Mock(pid=102)]
                discovery = target / "user-data/appdata/Redot/rah/bridge-probe.json"
                lock = discovery.with_suffix(".lock")
                real_barrier = gates.threading.Barrier(2)
                entered = []

                def start(index, command, **kw):
                    entered.append(index)
                    # This second barrier proves launches overlap, rather than merely
                    # asserting that a ThreadPoolExecutor was constructed.
                    real_barrier.wait(timeout=2)
                    self.assertNotIn("-d", command)
                    self.assertEqual(command[command.index("--audio-driver") + 1], "Dummy")
                    if index == 0:
                        (target / "project/.godot").mkdir(parents=True)
                        lock.mkdir(parents=True)
                        (lock / "owner.json").write_text(json.dumps({"pid": 902 if fault == "lock_owner" else 901,
                                                                    "instance_id": "instance"}))
                        discovery.write_text(json.dumps({"pid": 901, "port": 1234, "token": "secret"}))
                        if fault == "extra_discovery":
                            (discovery.parent / "bridge-extra.json").write_text("{}")
                    text = "RAH bridge: listening\n" if index == 0 else "WARNING: " + warning + "\n"
                    text += "RAH gate ready: " + str(901 + index) + "\n"
                    if index == 1 and fault == "two_listeners":
                        text += "RAH bridge: listening\n"
                    if index == 1 and fault == "warning":
                        text += "WARNING: unexpected\n"
                    processes[index].stdout = io.BytesIO(text.encode())
                    processes[index].poll.return_value = None
                    def wait(**_):
                        if index == 0:
                            discovery.unlink(missing_ok=True)
                            shutil.rmtree(lock, ignore_errors=True)
                        return 0
                    processes[index].wait.side_effect = wait
                    return processes[index]

                for i, job in enumerate(jobs):
                    job.start.side_effect = lambda command, _i=i, **kw: start(_i, command, **kw)
                def http(*_, **kwargs):
                    if kwargs.get("on_request_sent"):
                        kwargs["on_request_sent"]()
                    if fault == "project":
                        (target / "project/extra.uid").write_text("mutation")
                    return 200, {"ready": True, "quitting": True}
                with patch.object(gates, "ProcessJob", side_effect=jobs), \
                        patch.object(gates, "handoff_bridge_file", return_value=discovery), \
                        patch.object(gates, "handoff_http", side_effect=http), \
                        patch.object(gates.time, "sleep"), \
                        patch.object(gates.time, "monotonic", side_effect=itertools.count()):
                    if fault:
                        with self.assertRaises(gates.HandoffFailure):
                            gates.handoff_simultaneous_people(Path("editor"), source, target, "rah")
                    else:
                        gates.handoff_simultaneous_people(Path("editor"), source, target, "rah")
                self.assertEqual(set(entered), {0, 1})
                for job in jobs:
                    job.close.assert_called_once()


if __name__ == "__main__":
    unittest.main()
