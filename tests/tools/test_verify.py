"""Checked delivery tests use synthetic identities and disposable archives."""

import hashlib
import io
import json
from pathlib import Path
import sys
from unittest.mock import MagicMock
import zipfile

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_verify as verifier


@pytest.fixture
def package(tmp_path, monkeypatch):
    monkeypatch.setattr(verifier, "BUNDLE", tmp_path)
    monkeypatch.setattr(verifier, "private_tokens", lambda: ["sample_identity"])
    (tmp_path / "licenses").mkdir()
    files = {"project.godot": b"config_version=5", "export_presets.cfg": b"[preset.0]"}
    for name in verifier.NOTICES:
        body = b"Copyright upstream contributors"
        (tmp_path / "licenses" / name).write_bytes(body)
        files["third_party/Redot/" + name] = body

    def make(extra=None, kind="source", config=None, expected=None):
        path = tmp_path / "sample.zip"
        entries = {**files, **(extra or {})}
        if kind == "windows":
            del entries["project.godot"], entries["export_presets.cfg"]
        with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as archive:
            for name, content in entries.items():
                if content is not None:
                    archive.writestr(name, content)
        original = hashlib.sha256(path.read_bytes()).hexdigest()
        report = verifier.verify(path, kind, config, expected)
        assert report["sha256"] == original
        assert "sample_identity" not in json.dumps(report).lower()
        return report
    return make


@pytest.mark.parametrize("encoding", ["utf-8", "utf-16-le", "utf-16-be"])
@pytest.mark.parametrize("data", ["Sample_Identity", "Z" + ":/fixture/source", "/" + "home" + "/fixture/test",
                                  "/" + "x" + "/fixture/name", "Users" + chr(92) + "fixture"])
def test_private_bytes_stop_before_rebuild(package, encoding, data):
    r = package({"script.bin": b"!" + data.encode(encoding)}, config="unused")
    assert r["status"] == "failed" and "rebuild" not in r
    assert r["findings"][0]["code"] in {"machine_path", "local_identifier"}


def test_checked_credits_and_safe_data(package):
    r = package({"third_party/vendor/LICENSE": b"Copyright 2026 upstream maintainers",
                 "src/script.gd": b'load("res://folder/image.png")',
                 "scene.tscn": b"ABC+/" + b"x/ABCDEF///" + b"f/zPQ==",
                 "font.otf": b"\x80(/" + b"A/" + b"X/\x90"})
    assert r["status"] == "static_only" and not r["findings"]


@pytest.mark.parametrize(("name", "value", "reason"), [
    ("tests/trace.gd", b"dev", "development_file"),
    ("Sample_Identity/file.cfg", b"data", "private_name"),
    ("third_party/Redot/LICENSE.txt", None, "missing_notice"),
    ("third_party/Redot/AUTHORS.md", b"edited", "notice_mismatch"),
    ("export_presets.cfg", None, "missing_input"),
    ("unrelated.exe", b"player", "unexpected_build"),
    ("../escape", b"data", "unsafe_member"),
    ("PROJECT.GODOT", b"duplicate", "unsafe_member"),
    ("bad.zip", b"bad", "archive_failed"),
])
def test_reject(package, name, value, reason):
    r = package({name: value})
    assert r["status"] == "failed" and r["findings"][0]["code"] == reason


def test_nested_member_and_expansion_limit(package, monkeypatch):
    stream = io.BytesIO()
    with zipfile.ZipFile(stream, "w", zipfile.ZIP_DEFLATED) as archive:
        archive.writestr("embedded.bin", b"Sample_Identity" + bytes(10000))
    extra = {"doc.docx": stream.getvalue()}
    assert any(f["member"] == "doc.docx!embedded.bin" for f in package(extra)["findings"])
    monkeypatch.setattr(verifier, "MAX_MEMBER", 1024)
    assert package(extra)["findings"][-1]["code"] == "archive_limit"


def test_player_pair_and_unexpected_file(package):
    player = {"Game.exe": b"MZexe", "Game.pck": b"GDPCpack"}
    assert package(player, "windows")["status"] == "passed"
    assert package({"Game.exe": b"MZexe"}, "windows")["status"] == "failed"
    assert package({**player, "Game.pck": b"broken"}, "windows")["status"] == "failed"
    assert package({**player, "old.pck": b"GDPCpack"}, "windows")["status"] == "failed"
    assert package({**player, "Game.exe": b"MZSample_Identity"}, "windows")["status"] == "failed"
    assert package({**player, "notes.csv": b"private"}, "windows")["status"] == "failed"


def test_verified_pair_requires_matching_pack(package, monkeypatch):
    player = {"Game.exe": b"MZexe", "Game.pck": b"GDPCpack"}
    pin = package(player, "windows")["pack_sha256"]
    assert pin == hashlib.sha256(player["Game.pck"]).hexdigest()
    monkeypatch.setattr(verifier, "rebuild", lambda p, c, summary: summary.update(pack_sha256=pin))
    assert package(config="trusted", expected=pin)["status"] == "passed"
    mismatch = package(config="trusted", expected="0" * 64)
    assert mismatch["status"] == "failed" and mismatch["findings"] == [{"code": "pack_mismatch"}]
    assert package(expected=pin)["status"] == "failed"
    assert package(player, "windows", expected=pin)["status"] == "failed"
    assert package(config="trusted", expected="")["status"] == "failed"


def test_rebuild_failure_and_changed_zip_do_not_pass(package, monkeypatch):
    def failed(project, config, summary):
        assert (project / "project.godot").is_file()
        raise RuntimeError("Sample_Identity")
    monkeypatch.setattr(verifier, "rebuild", failed)
    assert package(config="trusted")["findings"] == [{"code": "rebuild_failed"}]

    def changed(project, config, summary):
        (verifier.BUNDLE / "sample.zip").write_bytes(b"different")
    monkeypatch.setattr(verifier, "rebuild", changed)
    assert package(config="trusted")["findings"] == [{"code": "changed_zip"}]


def test_invalid_script_preserves_reason_and_closes_launcher(package, monkeypatch):
    child = MagicMock()
    child.__enter__.return_value = child
    child.wait.return_value = 0
    replies = {1: {}, 3: {"ready": True}, 4: {"truncated": False, "files": []},
               5: {"total": 1, "invalid": 1, "scripts": [{"warnings": []}]}}
    child.stdout = iter(json.dumps({"id": key, "result": {"structuredContent": value}})
                        for key, value in replies.items())
    monkeypatch.setattr(verifier.subprocess, "CREATE_NO_WINDOW", 0, raising=False)
    monkeypatch.setattr(verifier.subprocess, "Popen", lambda *args, **kwargs: child)
    report = package(config="trusted")
    assert report["findings"] == [{"code": "invalid_scripts"}]
    assert report["rebuild"]["stage"] == "script_validate"
    child.stdin.close.assert_called_once()
    child.wait.assert_called_once_with(timeout=30)
    child.kill.assert_not_called()
