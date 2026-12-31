"""A scene save that cannot write one external resource keeps its edit, and the same save works once it can."""

from __future__ import annotations

from pathlib import Path
import hashlib
import re
import stat

import rah_build

from .addons import addons_call, addons_require
from .common import fresh_fixture, initialize, start_client


SCENE, FONT = "res://main.tscn", "res://font.tres"
OLD, NEW = 20, 31


def check_save_retry(cfg: rah_build.Config, tmp: Path) -> None:
    """The scene itself is clean here, so only the failed external file can keep the project busy."""
    source = fresh_fixture(tmp, "save-retry")
    (source / FONT[6:]).write_text(
        f'[gd_resource type="LabelSettings" format=3]\n\n[resource]\nfont_size = {OLD}\n', encoding="utf-8")
    data = tmp / "save-retry-data"
    client = start_client(cfg, source, data, "save-retry")

    def call(tool, **args):
        return addons_call(client, tool, args)

    def files():
        """Every file beside the scene, so a temporary file left by the failed write also counts."""
        return {p.name: p.read_bytes() for p in root.iterdir() if p.is_file()}

    def state(disk, live, label):
        saved = re.search(r"^font_size = (\d+)$", font.read_text(encoding="utf-8"), re.M)
        addons_require(saved is not None and int(saved[1]) == disk, f"save retry {label}: file differs")
        value = next(p["value"] for p in call("property_list", resource=FONT, limit=1000)["properties"]
                     if p["name"] == "font_size")
        addons_require(value == live, f"save retry {label}: live value differs")

    def ready(expected, label):
        addons_require(call("editor_history", scene=SCENE)["global"]["unsaved"] is not expected,
                       f"save retry {label}: global history differs")
        addons_require(call("host_info")["upgrade_ready"] is expected, f"save retry {label}: readiness differs")
        if expected:
            hashes = call("project_snapshot")["files"]
            addons_require(all(hashes[p.name] == hashlib.sha256(p.read_bytes()).hexdigest()
                               for p in (font, root / SCENE[6:])), f"save retry {label}: snapshot differs")
        else:
            addons_call(client, "project_snapshot", error="busy")

    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"]).resolve()
        font = root / FONT[6:]
        # Only the session's own copy may be made read-only, never the fixture or a file a link leads to.
        addons_require(root.is_relative_to(data.resolve()) and font.resolve() == font and font.is_file(),
                       "save retry: project is not the disposable sandbox")

        call("node_set_property", scene=SCENE, node="Label", property="label_settings",
             value={"resource": FONT}, save=False)
        call("scene_save", path=SCENE)
        state(OLD, OLD, "baseline")
        ready(True, "baseline")

        call("resource_set_property", path=FONT, property="font_size", value=NEW, save=False)
        state(OLD, NEW, "unsaved edit")
        ready(False, "unsaved edit")

        before = files()
        mode = font.stat().st_mode
        try:
            font.chmod(mode & ~stat.S_IWRITE)
            addons_require(not font.stat().st_mode & stat.S_IWRITE, "save retry: file is still writable")
            addons_call(client, "scene_save", {"path": SCENE}, error="save_failed")
            addons_require(files() == before, "save retry failed save: project files differ")
            state(OLD, NEW, "failed save")
            ready(False, "failed save")
        finally:
            font.chmod(mode)

        # Access alone changes nothing. The same call then writes the edit that survived.
        addons_require(font.stat().st_mode == mode, "save retry: file mode was not restored")
        state(OLD, NEW, "access restored")
        ready(False, "access restored")
        call("scene_save", path=SCENE)
        state(NEW, NEW, "retry")
        ready(True, "retry")
    finally:
        code = client.close()
    addons_require(code == 0, "save retry client shutdown failed")
