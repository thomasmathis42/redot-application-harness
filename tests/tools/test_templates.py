"""Export template verification and sandbox-only installation; no real templates."""
import hashlib
import os
import subprocess
import sys
import threading
import zipfile
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import rah_templates as templates  # noqa: E402


def make_archive(path: Path, version: str = "9.9.stable\n", skip: str | None = None, payload: bytes = b"") -> str:
    with zipfile.ZipFile(path, "w") as archive:
        archive.writestr("templates/version.txt", version)
        for name in templates.FILES:
            if name != skip:
                archive.writestr("templates/" + name, b"payload-" + name.encode() + payload)
        archive.writestr("templates/linux_release.x86_64", b"unrelated")
        archive.writestr("templates/../escape.txt", b"escape")
    return hashlib.sha512(path.read_bytes()).hexdigest()


def make_sandbox(root: Path, session: str = "s1") -> Path:
    """A launcher-shaped session: <session>/user/appdata with the launcher's marker beside it."""
    user = root / "workspaces" / "pid" / session / "user"
    (user / "appdata").mkdir(parents=True)
    (user / templates.MARKER_NAME).write_text(f"{templates.MARKER_MAGIC}\n{session}\npid\n", encoding="utf-8")
    return user / "appdata"


def make_link(link: Path, target: Path) -> None:
    try:
        if os.name == "nt":
            subprocess.run(["cmd", "/d", "/c", "mklink", "/J", str(link), str(target)], check=True, capture_output=True)
        else:
            os.symlink(target, link, target_is_directory=True)
    except (OSError, subprocess.CalledProcessError):
        pytest.skip("cannot create a directory link here")


def config(**values):
    def get(section, key, default=None):
        return values.get(key, default)
    return SimpleNamespace(get=get)


def folder_names(folder: Path):
    return sorted(p.name for p in folder.iterdir())


def test_inputs_need_an_existing_archive_and_a_real_hash(tmp_path):
    archive = tmp_path / "templates.tpz"
    digest = make_archive(archive)
    assert templates.inputs(config(tpz=str(archive), sha512=digest.upper())) == (archive, digest)
    assert templates.inputs(config()) is None
    assert templates.inputs(config(tpz=str(archive))) is None
    assert templates.inputs(config(sha512=digest)) is None
    assert templates.inputs(config(tpz="<templates .tpz>", sha512=digest)) is None
    assert templates.inputs(config(tpz=str(archive), sha512="<sha512>")) is None
    assert templates.inputs(config(tpz=str(archive), sha512=digest[:-1])) is None
    assert templates.inputs(config(tpz=str(tmp_path / "missing.tpz"), sha512=digest)) is None


def test_install_verifies_then_extracts_only_the_needed_files(tmp_path):
    archive = tmp_path / "templates.tpz"
    digest = make_archive(archive)
    user = make_sandbox(tmp_path)
    folder = templates.install(archive, digest, user)
    assert folder == user / "Redot" / "export_templates" / "9.9.stable"
    assert folder_names(folder) == sorted(templates.FILES + ("version.txt",))
    assert (folder / "windows_release_x86_64.exe").read_bytes() == b"payload-windows_release_x86_64.exe"
    assert (folder / "version.txt").read_text() == "9.9.stable\n"
    assert not (user / "Redot" / "export_templates" / "escape.txt").exists()
    assert not (tmp_path / "escape.txt").exists()
    # Nothing but the published version folder is left in the templates folder.
    assert folder_names(folder.parent) == ["9.9.stable"]
    before = (folder / "windows_debug_x86_64.exe").stat().st_mtime_ns
    assert templates.install(archive, digest, user) == folder
    # An installation that already matches is left alone.
    assert (folder / "windows_debug_x86_64.exe").stat().st_mtime_ns == before
    assert folder_names(folder.parent) == ["9.9.stable"]


def test_install_refuses_a_different_archive_before_writing(tmp_path):
    archive = tmp_path / "templates.tpz"
    digest = make_archive(archive)
    user = make_sandbox(tmp_path)
    with pytest.raises(templates.TemplateError, match="sha512"):
        templates.install(archive, "0" * 128, user)
    with pytest.raises(templates.TemplateError, match="sha512"):
        templates.install(archive, digest[:-1] + ("0" if digest[-1] != "0" else "1"), user)
    assert not (user / "Redot").exists()


@pytest.mark.parametrize("version", ["../outside", "a/b", "", "x" * 65, "has space"])
def test_install_refuses_unsafe_version_names(tmp_path, version):
    archive = tmp_path / "templates.tpz"
    digest = make_archive(archive, version=version)
    with pytest.raises(templates.TemplateError, match="version"):
        templates.install(archive, digest, make_sandbox(tmp_path))


def test_install_refuses_incomplete_archives(tmp_path):
    archive = tmp_path / "templates.tpz"
    digest = make_archive(archive, skip="windows_release_x86_64.exe")
    user = make_sandbox(tmp_path)
    with pytest.raises(templates.TemplateError, match="lacks"):
        templates.install(archive, digest, user)
    assert not (user / "Redot").exists()


def test_install_refuses_folders_that_are_not_sandbox_sessions(tmp_path):
    archive = tmp_path / "templates.tpz"
    digest = make_archive(archive)

    person = tmp_path / "person" / "AppData" / "Roaming"
    person.mkdir(parents=True)
    with pytest.raises(templates.TemplateError, match="appdata folder of a sandbox"):
        templates.install(archive, digest, person)
    assert list(person.iterdir()) == []

    unmarked = tmp_path / "plain" / "user" / "appdata"
    unmarked.mkdir(parents=True)
    with pytest.raises(templates.TemplateError, match="marker is missing"):
        templates.install(archive, digest, unmarked)
    assert not (unmarked / "Redot").exists()

    bodies = ("not the marker\ns1\n", f"{templates.MARKER_MAGIC}\n", f"{templates.MARKER_MAGIC}\nother\n", f"{templates.MARKER_MAGIC}\n../s1\n")
    for index, body in enumerate(bodies):
        user = make_sandbox(tmp_path / f"marked-{index}")
        (user.parent / templates.MARKER_NAME).write_text(body, encoding="utf-8")
        with pytest.raises(templates.TemplateError, match="marker"):
            templates.install(archive, digest, user)
        assert not (user / "Redot").exists()

    # The marker names the session folder, so a copy of it in another session does not pass.
    donor = make_sandbox(tmp_path / "donor", session="s2")
    thief = tmp_path / "thief" / "workspaces" / "pid" / "s1" / "user"
    (thief / "appdata").mkdir(parents=True)
    (thief / templates.MARKER_NAME).write_text((donor.parent / templates.MARKER_NAME).read_text(encoding="utf-8"), encoding="utf-8")
    with pytest.raises(templates.TemplateError, match="marker"):
        templates.install(archive, digest, thief / "appdata")

    # Not a folder called appdata.
    user = make_sandbox(tmp_path / "named")
    other = user.parent / "elsewhere"
    other.mkdir()
    with pytest.raises(templates.TemplateError, match="appdata folder"):
        templates.install(archive, digest, other)


def test_install_refuses_links_in_the_destination_chain(tmp_path):
    archive = tmp_path / "templates.tpz"
    digest = make_archive(archive)
    outside = tmp_path / "outside"
    outside.mkdir()

    # A link where the templates folder goes.
    user = make_sandbox(tmp_path / "one")
    (user / "Redot").mkdir()
    make_link(user / "Redot" / "export_templates", outside)
    with pytest.raises(templates.TemplateError, match="plain folder"):
        templates.install(archive, digest, user)
    assert list(outside.iterdir()) == []

    # A link where the Redot folder goes.
    user = make_sandbox(tmp_path / "two")
    make_link(user / "Redot", outside)
    with pytest.raises(templates.TemplateError, match="plain folder"):
        templates.install(archive, digest, user)
    assert list(outside.iterdir()) == []

    # A link above the sandbox.
    real = tmp_path / "three-real"
    user = make_sandbox(real)
    make_link(tmp_path / "three-link", real)
    with pytest.raises(templates.TemplateError, match="link or junction"):
        templates.install(archive, digest, tmp_path / "three-link" / user.relative_to(real))
    assert not (user / "Redot").exists()

    # A link where the version folder goes.
    user = make_sandbox(tmp_path / "four")
    base = user / "Redot" / "export_templates"
    base.mkdir(parents=True)
    make_link(base / "9.9.stable", outside)
    with pytest.raises(templates.TemplateError, match="link"):
        templates.install(archive, digest, user)
    assert list(outside.iterdir()) == []


def test_intact_install_reuses_files_without_stage_writes(tmp_path):
    archive = tmp_path / "templates.tpz"
    digest = make_archive(archive)
    user = make_sandbox(tmp_path)
    folder = templates.install(archive, digest, user)
    base = folder.parent
    mtimes_before = {name: (folder / name).stat().st_mtime_ns for name in templates.FILES + ("version.txt",)}

    real_mkdir = Path.mkdir
    real_open = open
    real_sha256 = templates.sha256_of
    verified = []

    def guarded_mkdir(self, *args, **kwargs):
        if self.parent == base or self.name.startswith(".stage-"):
            raise AssertionError(f"unexpected stage directory created: {self}")
        return real_mkdir(self, *args, **kwargs)

    def guarded_open(file, mode="r", *args, **kwargs):
        if isinstance(file, (str, os.PathLike)) and any(flag in mode for flag in ("w", "x", "a", "+")):
            target_path = Path(file)
            if base in target_path.parents or target_path == base:
                raise AssertionError(f"unexpected write under export_templates: {target_path} ({mode})")
        return real_open(file, mode, *args, **kwargs)

    def tracking_sha256(path):
        verified.append(path.name)
        return real_sha256(path)

    with patch.object(Path, "mkdir", guarded_mkdir), \
            patch("builtins.open", guarded_open), \
            patch.object(Path, "write_text", side_effect=AssertionError("unexpected write_text")), \
            patch.object(templates, "_publish", side_effect=AssertionError("unexpected publish")), \
            patch.object(templates, "sha256_of", tracking_sha256):
        assert templates.install(archive, digest, user) == folder

    assert sorted(verified) == sorted(templates.FILES)
    assert {name: (folder / name).stat().st_mtime_ns for name in templates.FILES + ("version.txt",)} == mtimes_before
    assert folder_names(base) == ["9.9.stable"]


def test_same_size_corruption_alone_triggers_atomic_repair(tmp_path):
    archive = tmp_path / "templates.tpz"
    digest = make_archive(archive)
    user = make_sandbox(tmp_path)
    folder = templates.install(archive, digest, user)
    release = folder / "windows_release_x86_64.exe"
    original = release.read_bytes()
    corrupted = bytes([original[0] ^ 0xFF]) + original[1:]
    assert len(corrupted) == len(original) and corrupted != original
    release.write_bytes(corrupted)
    assert folder_names(folder) == sorted(templates.FILES + ("version.txt",))

    real_publish = templates._publish
    published = []

    def tracking_publish(*args, **kwargs):
        published.append(args)
        return real_publish(*args, **kwargs)

    with patch.object(templates, "_publish", tracking_publish):
        assert templates.install(archive, digest, user) == folder

    assert len(published) == 1
    assert release.read_bytes() == original
    assert (folder / "version.txt").read_text(encoding="utf-8") == "9.9.stable\n"
    assert folder_names(folder) == sorted(templates.FILES + ("version.txt",))
    assert folder_names(folder.parent) == ["9.9.stable"]


def test_an_archive_swapped_during_verification_is_refused(tmp_path):
    archive = tmp_path / "templates.tpz"
    digest = make_archive(archive)
    user = make_sandbox(tmp_path)
    folder = templates.install(archive, digest, user)
    base = folder.parent
    real_open = zipfile.ZipFile.open
    real_mkdir = Path.mkdir
    swapped = {"done": False}

    def swapping_open(self, name, *args, **kwargs):
        if not swapped["done"] and isinstance(name, zipfile.ZipInfo) and name.filename.startswith("templates/windows_"):
            swapped["done"] = True
            with open(archive, "r+b") as f:
                f.seek(-4, os.SEEK_END)
                f.write(b"EVIL")
        return real_open(self, name, *args, **kwargs)

    def guarded_mkdir(self, *args, **kwargs):
        if self.parent == base or self.name.startswith(".stage-"):
            raise AssertionError(f"unexpected stage directory created: {self}")
        return real_mkdir(self, *args, **kwargs)

    with patch.object(zipfile.ZipFile, "open", swapping_open), \
            patch.object(Path, "mkdir", guarded_mkdir), \
            patch.object(templates, "_publish", side_effect=AssertionError("unexpected publish")), \
            pytest.raises(templates.TemplateError, match="changed"):
        templates.install(archive, digest, user)

    assert swapped["done"]
    assert folder_names(base) == ["9.9.stable"]
    assert (folder / "windows_release_x86_64.exe").read_bytes() == b"payload-windows_release_x86_64.exe"


def test_install_replaces_a_same_size_altered_template(tmp_path):
    archive = tmp_path / "templates.tpz"
    digest = make_archive(archive)
    user = make_sandbox(tmp_path)
    folder = templates.install(archive, digest, user)
    release = folder / "windows_release_x86_64.exe"
    original = release.read_bytes()
    altered = bytes(b ^ 0x01 for b in original)
    assert len(altered) == len(original) and altered != original
    release.write_bytes(altered)
    (folder / "stray.partial").write_bytes(b"left over")
    assert templates.install(archive, digest, user) == folder
    assert release.read_bytes() == original
    assert not (folder / "stray.partial").exists()
    assert folder_names(folder.parent) == ["9.9.stable"]
    # An altered version marker is replaced as well.
    (folder / "version.txt").write_text("0.0.other\n")
    templates.install(archive, digest, user)
    assert (folder / "version.txt").read_text() == "9.9.stable\n"


def test_a_failed_install_leaves_the_previous_set_and_no_stage(tmp_path):
    archive = tmp_path / "templates.tpz"
    digest = make_archive(archive)
    user = make_sandbox(tmp_path)
    folder = templates.install(archive, digest, user)
    new_archive = tmp_path / "new.tpz"
    new_digest = make_archive(new_archive, payload=b"-new")

    real_open = zipfile.ZipFile.open
    calls = {"n": 0}

    def failing_open(self, name, *args, **kwargs):
        if isinstance(name, zipfile.ZipInfo) and name.filename.startswith("templates/windows_"):
            calls["n"] += 1
            if calls["n"] == 3:
                raise OSError("disk full")
        return real_open(self, name, *args, **kwargs)

    with patch.object(zipfile.ZipFile, "open", failing_open), pytest.raises(OSError, match="disk full"):
        templates.install(new_archive, new_digest, user)
    assert calls["n"] == 3
    assert (folder / "windows_release_x86_64.exe").read_bytes() == b"payload-windows_release_x86_64.exe"
    assert folder_names(folder.parent) == ["9.9.stable"]

    # The new set replaces the old one as a whole.
    templates.install(new_archive, new_digest, user)
    assert all((folder / name).read_bytes().endswith(b"-new") for name in templates.FILES)
    assert folder_names(folder.parent) == ["9.9.stable"]


def test_an_archive_swapped_during_the_install_is_refused(tmp_path):
    archive = tmp_path / "templates.tpz"
    digest = make_archive(archive)
    user = make_sandbox(tmp_path)
    real_open = zipfile.ZipFile.open
    swapped = {"done": False}

    def swapping_open(self, name, *args, **kwargs):
        if not swapped["done"] and isinstance(name, zipfile.ZipInfo) and name.filename.startswith("templates/windows_"):
            swapped["done"] = True
            with open(archive, "r+b") as f:
                f.seek(-4, os.SEEK_END)
                f.write(b"EVIL")
        return real_open(self, name, *args, **kwargs)

    with patch.object(zipfile.ZipFile, "open", swapping_open), pytest.raises((templates.TemplateError, zipfile.BadZipFile)):
        templates.install(archive, digest, user)
    base = user / "Redot" / "export_templates"
    assert folder_names(base) == []


def test_interrupted_installs_are_recovered(tmp_path):
    archive = tmp_path / "templates.tpz"
    digest = make_archive(archive)
    user = make_sandbox(tmp_path)
    base = user / "Redot" / "export_templates"
    # A stage from an interrupted run, and a previous set moved aside by an interrupted publish.
    (base / ".stage-9.9.stable-dead").mkdir(parents=True)
    (base / ".stage-9.9.stable-dead" / "windows_release_x86_64.exe").write_bytes(b"half")
    (base / ".old-8.8.stable-beef").mkdir()
    (base / ".old-8.8.stable-beef" / "version.txt").write_text("8.8.stable\n")
    (base / ".old-9.9.stable-cafe").mkdir()
    folder = templates.install(archive, digest, user)
    assert folder_names(base) == ["8.8.stable", "9.9.stable"]  # The set of the other version came back.
    assert (base / "8.8.stable" / "version.txt").read_text() == "8.8.stable\n"
    assert folder_names(folder) == sorted(templates.FILES + ("version.txt",))


def test_two_installers_at_once_publish_one_complete_set(tmp_path):
    archive = tmp_path / "templates.tpz"
    digest = make_archive(archive, payload=b"x" * 200_000)
    user = make_sandbox(tmp_path)
    errors = []
    gate = threading.Barrier(4)

    def run():
        try:
            gate.wait()
            templates.install(archive, digest, user)
        except Exception as error:  # noqa: BLE001 - reported below
            errors.append(error)

    threads = [threading.Thread(target=run) for _ in range(4)]
    for t in threads:
        t.start()
    for t in threads:
        t.join(120)
    assert not errors
    base = user / "Redot" / "export_templates"
    assert folder_names(base) == ["9.9.stable"]
    folder = base / "9.9.stable"
    assert folder_names(folder) == sorted(templates.FILES + ("version.txt",))
    for name in templates.FILES:
        assert (folder / name).read_bytes() == b"payload-" + name.encode() + b"x" * 200_000


def test_two_installer_processes_do_not_collide(tmp_path):
    archive = tmp_path / "templates.tpz"
    digest = make_archive(archive, payload=b"y" * 100_000)
    user = make_sandbox(tmp_path)
    ini = tmp_path / "local.ini"
    ini.write_text(f"[paths]\nwork = {tmp_path}\n[templates]\ntpz = {archive}\nsha512 = {digest}\n")
    script = Path(templates.__file__)
    processes = [subprocess.Popen([sys.executable, "-I", str(script), "install", "--config", str(ini), "--user-data", str(user)],
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) for _ in range(2)]
    results = [p.communicate(timeout=300) + (p.returncode,) for p in processes]
    assert [r[2] for r in results] == [0, 0], results
    base = user / "Redot" / "export_templates"
    assert folder_names(base) == ["9.9.stable"]
    assert folder_names(base / "9.9.stable") == sorted(templates.FILES + ("version.txt",))


def test_command_line_reports_missing_inputs_refuses_the_person_and_installs(tmp_path, capsys):
    archive = tmp_path / "templates.tpz"
    digest = make_archive(archive)
    ini = tmp_path / "local.ini"
    ini.write_text("[templates]\n")

    user = make_sandbox(tmp_path)
    with patch.object(sys, "argv", ["rah_templates.py", "install", "--config", str(ini), "--user-data", str(user)]):
        assert templates.main() == 1
    assert "inputs missing" in capsys.readouterr().err
    ini.write_text("missing section header")
    with patch.object(sys, "argv", ["rah_templates.py", "install", "--config", str(ini), "--user-data", str(user)]):
        assert templates.main() == 1
    assert capsys.readouterr().err.strip() == "invalid template configuration"
    ini.write_text(f"[templates]\ntpz = {archive}\nsha512 = {digest}\n")
    person = tmp_path / "person-appdata"
    person.mkdir()
    with patch.object(sys, "argv", ["rah_templates.py", "install", "--config", str(ini), "--user-data", str(person)]):
        assert templates.main() == 1
    error = capsys.readouterr().err
    assert "sandbox" in error and str(tmp_path) not in error
    assert list(person.iterdir()) == []
    with patch.object(sys, "argv", ["rah_templates.py", "install", "--config", str(ini), "--user-data", str(user)]):
        assert templates.main() == 0
    output = capsys.readouterr().out
    assert "export_templates/9.9.stable" in output
    assert str(tmp_path) not in output
