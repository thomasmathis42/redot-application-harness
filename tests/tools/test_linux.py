"""Check Linux staging without a compiler or a network checkout."""

from pathlib import Path
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_linux as linux  # noqa: E402
import rah_run  # noqa: E402


def test_staged_commands_find_native_player(tmp_path, monkeypatch):
    src = tmp_path / "src"
    (src / "bin").mkdir(parents=True)
    binary = src / "bin" / (linux.EDITOR + ".llvm")
    binary.write_bytes(b"fixture")
    linux.stage_runtime(src)
    out = tmp_path / "rah"
    assert (out / linux.EDITOR).read_bytes() == b"fixture"
    assert {p.name for p in (out / "tools").iterdir()} == {
        "rah_check.py", "rah_run.py", "rah_diagnose.py", "rah_scenarios.py", "rah_rules.py",
        "rah_groups.py", "rah_causes.py", "rah_locate.py", "rah_repair.py", "rah_timeline.py", "rah_submission.py",
        "rah_depth.py", "rah_context.py",
        "rah_coverage.py", "rah_boundaries.py", "rah_travel.py", "rah_inputs.py",
    }
    monkeypatch.setattr(sys, "platform", "linux")
    monkeypatch.setattr(rah_run, "__file__", str(out / "tools" / "rah_run.py"))
    parser = rah_run.runner_parser("test")
    assert parser.get_default("redot") == out / linux.EDITOR


@pytest.mark.parametrize("head,dirty", [("unknown", ""), (linux.build.REDOT_COMMIT, "?? extra")])
def test_invalid_checkout_fails_before_staging(tmp_path, monkeypatch, head, dirty):
    source = tmp_path / "engine"
    (source / ".git").mkdir(parents=True)
    monkeypatch.setattr(linux.build, "git", lambda *args, **kw: head if "HEAD" in args else dirty)
    with pytest.raises(SystemExit):
        linux.prepare(source, tmp_path / "build")
    assert not (tmp_path / "build").exists()


def test_source_tree_cannot_contain_work_area(tmp_path):
    with pytest.raises(SystemExit):
        linux.prepare(tmp_path, tmp_path / "out")
    assert not (tmp_path / "out").exists()
