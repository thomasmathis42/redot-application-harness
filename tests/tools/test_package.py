"""Local packaging checks without an engine checkout or editor."""
import hashlib
import json
from pathlib import Path
import sys
from types import SimpleNamespace
import zipfile

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_package as release


def test_skill_inventory_checks_both_directions_and_ignores_prose():
    skill = "## Status\n\nRead `host_info`.\n\n- **Read:** `resource_read`,\n  `host_info`.\n\nUse `tools/list`."
    release.check_tool_inventory(skill, {"host_info", "resource_read"})
    with pytest.raises(RuntimeError, match="skill-only tools: .*host_info.*server-only tools: .*scene_read"):
        release.check_tool_inventory(skill, {"resource_read", "scene_read"})


@pytest.fixture
def config(tmp_path, monkeypatch):
    work = tmp_path / "build"
    binaries = work / "rah"
    binaries.mkdir(parents=True)
    source = work / "src"
    (source / "bin").mkdir(parents=True)
    (source / "bin/D3D12Core.dll").touch()
    for path in release.payload(work).values():
        if path.is_relative_to(work) and not path.exists():
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"test")
    (binaries / "build.local.ini").touch()
    (binaries / "editor.pdb").touch()
    marker = release.build.editor_marker(release.build.artifact_hashes(binaries, release.build.bin_manifest(source)))
    marker["launcher"] = release.build.launcher_marker(binaries)
    (binaries / "build.json").write_text(json.dumps(marker))
    monkeypatch.setattr(release, "gate_lock", lambda cfg: True)
    return SimpleNamespace(work=work, portable=False)


def test_boundary_checks_the_built_files_against_the_marker(config, monkeypatch):
    import rah_gates as gates

    results = []
    monkeypatch.setattr(gates, "record", lambda name, ok, detail: results.append((name, ok)))
    monkeypatch.setattr(gates, "run_bounded", lambda *args: (0, release.build.REDOT_COMMIT))
    monkeypatch.setattr(gates.check_boundary, "check", lambda *args: [])
    monkeypatch.setattr(gates.check_boundary, "changed_files", lambda *args: [])
    gates.gate_boundary(config)
    (config.work / "rah/rah.exe").write_bytes(b"stale")
    gates.gate_boundary(config)
    assert results == [("boundary", True), ("boundary", False)]


def test_changed_inputs_cannot_relabel_a_build(config, monkeypatch):
    build = release.build
    module = {"module": "before", "patch_series": "same"}
    monkeypatch.setattr(build, "editor_marker", lambda hashes: dict(module, editor=hashes))
    for name in ("reset_source", "apply_patches", "sync_module", "trim_paths", "scons_args"):
        monkeypatch.setattr(build, name, lambda *args: None)
    monkeypatch.setattr(build.check_boundary, "check", lambda *args: [])
    monkeypatch.setattr(build, "msvc_env", lambda cfg: {})

    def compile_editor(*args, env, **kwargs):
        assert env["RAH_MODULE_HASH"] == "before"
        module["module"] = "after"

    monkeypatch.setattr(build, "run", compile_editor)
    monkeypatch.setattr(build, "copy_bins", lambda *args, **kwargs: pytest.fail("copied stale editor"))
    previous = (config.work / "rah/build.json").read_bytes()
    with pytest.raises(SystemExit):
        build.stage_rah(config, config.work / "src")
    assert (config.work / "rah/build.json").read_bytes() == previous


@pytest.mark.parametrize("encoding,offset", [("ascii", 0), ("utf-16-le", 0), ("utf-16-le", 1)])
def test_portable_rejects_foreign_build_paths(tmp_path, encoding, offset):
    root = tmp_path / "bundle"
    root.mkdir()
    binary = root / "engine.exe"
    binary.write_bytes(b"res://maps/yard.tscn\0https://example.org/files")
    release.check_files(root, tmp_path, portable=True)
    for literal in ("X:" + "\\runner\\build\\game.pdb", "/" + "home" + "/builder/game.cpp"):
        binary.write_bytes(b"!" * offset + literal.encode(encoding))
        with pytest.raises(RuntimeError, match="machine identifier"):
            release.check_files(root, tmp_path, portable=True)


def test_portable_uses_no_sdk_libraries_or_test_payload(tmp_path, config):
    ini = tmp_path / "build.ini"
    ini.write_text("[paths]\nwork = scratch\n[build]\nportable = yes\n"
                   "[windows]\nangle_libs = stale\naccesskit_sdk_path = stale\n")
    args = release.build.scons_args(release.build.Config(ini), [])
    assert {"d3d12=no", "accesskit=no", "module_openxr_enabled=no", "tests=no"} <= set(args)
    assert all("stale" not in opt for opt in args)
    config.portable = True
    with pytest.raises(RuntimeError, match="SDK libraries"):
        release.package(config, tmp_path / "install")


def test_bundle_only_exposes_verified_installation(tmp_path, config, monkeypatch):
    output = tmp_path / "install"
    def verify(root, scratch):
        assert not output.exists()
        assert scratch.is_dir()
        assert (root / "example/project.godot").is_file()
        assert (root / "bridge/addons/rah_bridge/plugin.cfg").is_file()
        assert len(list(root.rglob("SKILL.md"))) == 3
        assert (root / "D3D12Core.dll").is_file()
        for name in ("signalsmith-linear", "signalsmith-stretch"):
            assert (root / f"licenses/{name}.txt").is_file()
        assert not list(root.rglob("*.ini")) and not list(root.rglob("*.pdb"))
    monkeypatch.setattr(release, "smoke", verify)
    release.package(config, output)
    archive = next(output.glob("*.zip"))
    assert archive.with_suffix(".zip.sha256").read_text().split()[0] == hashlib.sha256(archive.read_bytes()).hexdigest()
    with zipfile.ZipFile(archive) as bundle:
        assert bundle.namelist() == sorted(p.relative_to(output).as_posix() for p in (output / "rah").rglob("*") if p.is_file())
        for name in bundle.namelist():
            assert bundle.read(name) == (output / name).read_bytes()
    with pytest.raises(RuntimeError, match="new folder"):
        release.package(config, output)


@pytest.mark.parametrize("failure", ["marker", "dependency", "binary", "source", "scan", "smoke", "drift"])
def test_bad_package_is_never_installed(tmp_path, config, monkeypatch, failure):
    binaries = config.work / "rah"
    if failure == "marker":
        (binaries / "build.json").write_text("{}")
    if failure == "dependency":
        (binaries / "D3D12Core.dll").unlink()
    if failure == "binary":
        (binaries / "rah.exe").write_bytes(b"stale")
    if failure == "source":
        monkeypatch.setattr(release.build, "patch_series_hash", lambda: "stale")
    if failure == "scan":
        (config.work / "src/LICENSE.txt").write_bytes(b"x" + str(config.work).encode("utf-16-le"))
    def fail(root, scratch):
        if failure == "drift":
            (root / "example/.godot").mkdir()
            (root / "example/.godot/cache").touch()
            return
        assert failure == "smoke"
        raise RuntimeError("failed smoke test")
    monkeypatch.setattr(release, "smoke", fail)
    with pytest.raises(RuntimeError, match={"marker": "marker", "dependency": "missing", "scan": "machine identifier",
                                           "binary": "marker", "source": "marker", "drift": "installed files changed",
                                           "smoke": "failed smoke test"}[failure]):
        release.package(config, tmp_path / "install")
    assert list(tmp_path.iterdir()) == [config.work]
