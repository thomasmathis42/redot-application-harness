"""M10.3e skeleton and animation library import checks for the MCP gate.

Instances an imported two-bone GLB beside a local AnimationPlayer, reads the skeleton and copies the
model's animations into a library on the local player. Track paths must be rebased onto the local
player's root while the instanced source stays as imported. Covers save:false, close/reload,
one-step undo/redo and exact transaction_revert; refusals leave files, history and transactions
unchanged.
"""
from __future__ import annotations

import math
import re
from pathlib import Path

import rah_build

from .addons import addons_call, addons_require
from .assets import animated_glb, upload_asset
from .common import REPO, fresh_fixture, initialize, start_client

SKELETON = "Model/Skeleton3D"
SOURCE = "Model/AnimationPlayer"
LIBRARY = "moves"
NUMBER = re.compile(r"[-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?")


def _numbers(value) -> list[float]:
    """Flatten an encoded Variant ({type, text}, a list or a number) into its components."""
    if isinstance(value, bool):
        return []
    if isinstance(value, (int, float)):
        return [float(value)]
    if isinstance(value, dict):
        text = value.get("text")
        if isinstance(text, str):
            return [float(n) for n in NUMBER.findall(text[text.find("(") + 1:])]
        return [n for item in value.values() for n in _numbers(item)]
    if isinstance(value, list):
        return [n for item in value for n in _numbers(item)]
    return []


def _near(a: float, b: float, slack: float = 1e-3) -> bool:
    return abs(a - b) <= slack


def check_motion_3d(cfg: rah_build.Config, tmp: Path) -> None:
    from .protocol import protocol_snapshot

    project = fresh_fixture(tmp, "motion-project")
    # This existing instance has an empty clip followed by unsupported value tracks.
    (project / "keys.tscn").write_bytes((REPO / "tests/fixtures/differential/keys.tscn").read_bytes())
    client = start_client(cfg, project, tmp / "motion-data", "motion")
    scene = "res://rig.tscn"

    def call(tool, **args):
        return addons_call(client, tool, args)

    def history():
        return call("editor_history", scene=scene)

    def transactions():
        return [t["id"] for t in call("transaction_list")["transactions"]]

    def text():
        return (root / "rig.tscn").read_bytes()

    def others():
        return {name: digest for name, digest in protocol_snapshot(root).items() if name != "rig.tscn"}

    def names():
        return {item["name"] for item in call("animation_keys", scene=scene, player="Player")["animations"]}

    def tracks(animation):
        """Tracks as comparable (type, path, ((time, components), ...)) tuples."""
        data = call("animation_keys", scene=scene, player="Player", animation=LIBRARY + "/" + animation)
        addons_require(data.get("in_scene") is True and _near(data.get("length", 0), 1),
                       "imported animation is not a 1 s scene animation: " + animation)
        result = []
        for track in data["tracks"]:
            addons_require(not track["imported"] and not track["compressed"] and track["key_count"] == len(track["keys"]),
                           "imported track shape differs: " + animation)
            result.append((track["type"], track["path"],
                           tuple((key["time"], tuple(_numbers(key["value"]))) for key in track["keys"])))
        return result

    def source_tracks():
        return {name: call("animation_keys", scene=scene, player=SOURCE, animation=name)["tracks"]
                for name in ("Slide", "Tilt")}

    def moves():
        """Check both imported animations and return them for later comparisons."""
        slide, tilt = tracks("Slide"), tracks("Tilt")
        addons_require(source_tracks() == originals, "source animation changed")
        for label, group in (("Slide", slide), ("Tilt", tilt)):
            expected = [(track["type"], "Model/" + track["path"],
                         tuple((key["time"], tuple(_numbers(key["value"]))) for key in track["keys"]))
                        for track in originals[label]]
            addons_require(group == expected, label + " keys differ from the imported GLB")
            addons_require(group and all(path.startswith(SKELETON + ":") and kind in ("position_3d", "rotation_3d", "scale_3d")
                                         for kind, path, _ in group), label + " tracks were not rebased onto the player root")
        sliding = [keys for kind, path, keys in slide if kind == "position_3d" and path == SKELETON + ":Tip"]
        addons_require(len(sliding) == 1, "Slide lacks one Tip position track")
        # The GLB importer optimizes key times and the peak may land one sample off the midpoint.
        xs = [v for _, v in sliding[0]]
        addons_require(all(len(v) == 3 and _near(v[1], 1) and _near(v[2], 0) for v in xs)
                       and _near(xs[0][0], 0) and _near(xs[-1][0], 0) and max(v[0] for v in xs) > 0.9,
                       "Slide does not move Tip along x and back")
        turning = [keys for kind, _, keys in tilt if kind == "rotation_3d"]
        addons_require(len(turning) == 1 and len(turning[0]) >= 2, "Tilt lacks one rotation track")
        quats = [values for _, values in turning[0]]
        addons_require(all(len(q) == 4 and _near(q[0], 0) and _near(q[1], 0) and _near(math.hypot(q[2], q[3]), 1)
                           for q in quats) and 0.34 < max(q[2] for q in quats) < 0.4,
                       "Tilt does not rotate around Z")
        return slide, tilt

    def bring(save=None, library=LIBRARY):
        args = dict(scene=scene, player="Player", source=SOURCE, library=library)
        if save is not None:
            args["save"] = save
        position, kept = history()["position"], others()
        data = call("animation_library_import", **args)
        full = data.get("animations")
        addons_require(data.get("scene") == scene and data.get("player") == "Player" and data.get("source") == SOURCE
                       and data.get("library") == library and data.get("history") == "scene",
                       "animation_library_import result differs")
        addons_require(isinstance(full, list) and len(full) == len(set(full))
                       and set(full) - {library + "/RESET"} == {library + "/Slide", library + "/Tilt"},
                       "animation_library_import animations differ")
        addons_require(isinstance(data.get("transaction"), dict) == (save is not False)
                       and history()["position"] == position + 1
                       and history()["unsaved"] is (save is False), "animation_library_import save metadata differs")
        addons_require(set(full) <= names(), "imported animations are not on the player")
        addons_require(others() == kept, "animation_library_import changed a file other than the scene")
        return data

    def refuse(tool, args, error, reason=None, *, protocol=False):
        before, steps, ids = protocol_snapshot(root), history(), transactions()
        if protocol:
            reply = client.request("tools/call", {"name": tool, "arguments": args})
            addons_require(reply.get("error", {}).get("code") == -32602, tool + " schema did not reject " + error)
        else:
            addons_call(client, tool, args, error=error, mentions=reason)
        addons_require(protocol_snapshot(root) == before and history() == steps and transactions() == ids,
                       tool + " refusal changed files or history: " + error)

    def absent(label):
        addons_require(not any(name.startswith(LIBRARY + "/") for name in names()), label)

    try:
        initialize(client)
        root = Path(call("host_info")["project"]["path"])
        tools = {t["name"]: t["inputSchema"] for t in client.request("tools/list")["result"]["tools"]}
        im, sk = tools["animation_library_import"], tools["skeleton_info_3d"]
        addons_require(set(im["properties"]) == {"scene", "player", "source", "library", "save"}
                       and {"scene", "player", "source", "library"} == set(im["required"])
                       and im["properties"]["save"]["default"] is True, "animation_library_import schema differs")
        addons_require(set(sk["required"]) == {"scene", "node"} and set(sk["properties"]) == {"scene", "node"},
                       "skeleton_info_3d schema differs")

        upload_asset(client, "res://model.glb", animated_glb())
        call("scene_build", path=scene, nodes=[dict(name="World", type="Node3D"),
                                               dict(name="Model", instance="res://model.glb"),
                                               dict(name="Keys", instance="res://keys.tscn"),
                                               dict(name="Rig", type="Node3D"),
                                               dict(name="Nested", parent="Rig", type="AnimationPlayer"),
                                               dict(name="Player", type="AnimationPlayer")])
        call("scene_open", path=scene)
        call("scene_save", path=scene)
        pristine = text()
        originals = source_tracks()
        absent("a new player already has the library")

        # The skeleton read reports both bones in index order and changes nothing.
        before, steps, ids = protocol_snapshot(root), history(), transactions()
        info = call("skeleton_info_3d", scene=scene, node=SKELETON)
        bones = info.get("bones")
        addons_require(info.get("bone_count") == 2 and isinstance(bones, list) and len(bones) == 2
                       and [(b.get("name"), b.get("index"), b.get("parent")) for b in bones] == [("Root", 0, -1), ("Tip", 1, 0)],
                       "skeleton_info_3d bones differ")
        for bone in bones:
            rest, pose = _numbers(bone.get("rest")), _numbers(bone.get("pose"))
            addons_require(len(rest) == len(pose) and len(rest) >= 12 and all(math.isfinite(v) for v in rest + pose)
                           and all(_near(a, b, 1e-5) for a, b in zip(rest, pose)),
                           "skeleton_info_3d rest or pose differs for " + str(bone.get("name")))
        addons_require(protocol_snapshot(root) == before and history() == steps and transactions() == ids,
                       "skeleton_info_3d changed files or history")
        good_info = dict(scene=scene, node=SKELETON)
        refuse("skeleton_info_3d", dict(good_info, node="Player"), "bad_argument", "not_skeleton")
        refuse("skeleton_info_3d", dict(good_info, node="Missing"), "not_found")
        refuse("skeleton_info_3d", dict(good_info, node=7), "number node", protocol=True)
        refuse("skeleton_info_3d", dict(good_info, extra=1), "unknown argument", protocol=True)
        for key in ("scene", "node"):
            refuse("skeleton_info_3d", {k: v for k, v in good_info.items() if k != key}, "missing " + key, protocol=True)

        # Unsaved import: readable from the live scene, absent from disk, gone after a discarded reload.
        bring(save=False)
        addons_require(text() == pristine, "unsaved import reached disk")
        first = moves()
        call("scene_close", path=scene, discard=True)
        call("scene_open", path=scene)
        addons_require(text() == pristine, "discarding an unsaved import changed the scene file")
        absent("unsaved import survived a reload")

        # One undo step removes the whole library, one redo step restores it.
        bring(save=False)
        addons_require(moves() == first, "repeated import differs, so the source changed")
        call("editor_undo", scene=scene, save=True)
        addons_require(text() == pristine, "import undo differs")
        absent("import undo left animations behind")
        call("editor_redo", scene=scene, save=True)
        addons_require(text() != pristine and moves() == first, "import redo differs")
        call("editor_undo", scene=scene, save=True)
        addons_require(text() == pristine, "import undo after redo differs")
        absent("import undo after redo left animations behind")

        # Saved import survives a reload; a second import under the same name is refused.
        data = bring()
        saved = text()
        addons_require(saved != pristine and b"AnimationLibrary" in saved and LIBRARY.encode() in saved,
                       "saved import did not persist an animation library")
        call("scene_close", path=scene)
        call("scene_open", path=scene)
        addons_require(moves() == first, "saved import differs after reload")

        good = dict(scene=scene, player="Player", source=SOURCE, library=LIBRARY)
        refuse("animation_library_import", good, "bad_argument", "collision")
        refuse("animation_library_import", dict(good, save=False), "bad_argument", "collision")
        fresh = dict(good, library="other")
        for name in ("", " other", "bad:name", "bad/name"):
            refuse("animation_library_import", dict(fresh, library=name), "bad_argument", "bad_name")
        refuse("animation_library_import", dict(fresh, player="."), "bad_argument", "not_animation_player")
        refuse("animation_library_import", dict(fresh, player=SOURCE), "not_editable")
        refuse("animation_library_import", dict(fresh, source="Model"), "bad_argument", "not_animation_player")
        refuse("animation_library_import", dict(fresh, source="Player"), "bad_argument", "not_instanced")
        refuse("animation_library_import", dict(fresh, source="Keys/Player"), "bad_argument", "unsupported_track")
        addons_require("other/idle" not in names(), "unsupported library partially copied")
        refuse("animation_library_import", dict(fresh, player="Missing"), "not_found")
        refuse("animation_library_import", dict(fresh, source="Missing"), "not_found")
        refuse("animation_library_import", dict(fresh, save="yes"), "string save", protocol=True)
        refuse("animation_library_import", dict(fresh, library=3), "number library", protocol=True)
        refuse("animation_library_import", dict(fresh, extra=1), "unknown argument", protocol=True)
        for key in ("scene", "player", "source", "library"):
            refuse("animation_library_import", {k: v for k, v in fresh.items() if k != key}, "missing " + key, protocol=True)
        addons_require(text() == saved and moves() == first, "import refusals changed the library")

        # Revert restores the exact bytes; the library is gone and can be imported again unchanged.
        call("transaction_revert", id=data["transaction"]["id"])
        addons_require(text() == pristine, "import revert not exact")
        call("scene_open", path=scene)
        absent("import revert left animations behind")
        bring(save=False)
        addons_require(moves() == first, "import after revert differs, so the source changed")
        call("editor_undo", scene=scene, save=True)
        addons_require(text() == pristine, "final undo differs")
        call("animation_library_import", **dict(good, player="Rig/Nested", save=False))
        nested = call("animation_keys", scene=scene, player="Rig/Nested", animation="moves/Slide")
        addons_require(nested["tracks"] and all(track["path"] == "../Model/Skeleton3D:Tip" for track in nested["tracks"]),
                       "nested player lost the original bone target")
        call("editor_undo", scene=scene, save=True)
        addons_require(text() == pristine, "nested import undo differs")
    finally:
        addons_require(client.close() == 0, "motion client did not shut down")
