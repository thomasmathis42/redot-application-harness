"""M10.14. game_run checks_3d regression coverage for the MCP gate (movement and camera).

Runs a temporary data-only 3D fixture headless. A typed driver walks a hero 2.4 m along -Z for
physics frames 1..60 under a looping "Stride" clip, then stands under a looping "Loiter" clip, with
a real AnimationPlayer advancing on physics time. A fixed Camera3D watches the hero's box mesh.
Scene variants turn the model around, keep the walk clip playing at rest, put a wall in the sight
line, swap walls during the run and move the camera up close. Covers both checks together, each failure code, incomplete
evidence, omission, the schema and argument refusals that touch nothing. Pursuit runs elsewhere.
"""
from __future__ import annotations

from pathlib import Path

import rah_build

from .addons import addons_call, addons_require
from .common import fresh_fixture, initialize, start_client

PROJECT = """config_version=5

[application]

config/name="RAH Checks 3D Fixture"
run/main_scene="res://good.tscn"
config/features=PackedStringArray("4.4")

[display]

window/size/viewport_width=640
window/size/viewport_height=360
window/stretch/mode="viewport"

[rendering]

renderer/rendering_method="gl_compatibility"
"""

# 0.04 m per physics frame for frames 1..60, then at rest. Clips advance on physics time so the
# clip position tracks the sampled time exactly.
DRIVER = """extends Node3D

const STEP: float = 0.04
const WALK_FRAMES: int = 60

@export var turned: bool = false
@export var keep_walking: bool = false
@export var swap_walls: bool = false

var frames: int = 0

@onready var hero: Node3D = $Hero
@onready var player: AnimationPlayer = $Hero/Model/Player


func _ready() -> void:
\tvar library: AnimationLibrary = AnimationLibrary.new()
\tlibrary.add_animation(&"Stride", _clip(0.8))
\tlibrary.add_animation(&"Loiter", _clip(1.6))
\tplayer.add_animation_library(&"", library)
\tplayer.callback_mode_process = AnimationMixer.ANIMATION_CALLBACK_MODE_PROCESS_PHYSICS
\tif turned:
\t\t($Hero/Model as Node3D).rotation.y = PI
\tplayer.play(&"Stride")


func _clip(length: float) -> Animation:
\tvar clip: Animation = Animation.new()
\tclip.length = length
\tclip.loop_mode = Animation.LOOP_LINEAR
\tvar track: int = clip.add_track(Animation.TYPE_VALUE)
\tclip.track_set_path(track, NodePath("Limb:position"))
\tclip.track_insert_key(track, 0.0, Vector3.ZERO)
\tclip.track_insert_key(track, length * 0.5, Vector3(0.0, 0.1, 0.0))
\tclip.track_insert_key(track, length, Vector3.ZERO)
\treturn clip


func _physics_process(_delta: float) -> void:
\tframes += 1
\tif swap_walls:
\t\t_swap_walls()
\tif frames > WALK_FRAMES:
\t\treturn
\thero.position.z -= STEP
\tif frames == WALK_FRAMES and not keep_walking:
\t\tplayer.play(&"Loiter")


# Wall hides the hero, then Screen does, then Wall covers one side of it, then all of it again.
func _swap_walls() -> void:
\tvar wall_x: float = 0.0
\tif frames >= 15 and frames < 45:
\t\twall_x = 20.0
\telif frames >= 45 and frames < 75:
\t\twall_x = 1.55
\t($Wall as Node3D).position.x = wall_x
\t($Screen as Node3D).position.x = 0.0 if frames >= 15 and frames < 45 else 20.0
"""

MODEL, PLAYER, SUBJECT = "Hero/Model", "Hero/Model/Player", "Hero/Model/Body"
WALK, IDLE = "Stride", "Loiter"
# Frame 60 is left out: whether its sample lands before or after the stop is not this gate's concern.
MOTION_AT = [0, 0.25, 0.5, 0.75, 1.25, 1.5, 1.75, 2]
VIEW_AT = [0, 0.5, 1.5, 2]
FINDING_KEYS = {"code", "node", "frame", "message"}
OCCLUDED_KEYS = FINDING_KEYS | {"blocked", "samples", "blockers", "first_frame", "consecutive_samples"}
STATUSES = {"passed", "failed", "incomplete"}


def _scene(*, flags: str = "", camera_z: float = 4.0, wall: bool = False, screen: bool = False) -> str:
    """Hero box at the origin facing -Z, camera on the +Z side looking down -Z."""
    text = ('[gd_scene load_steps=4 format=3]\n\n'
            '[ext_resource type="Script" path="res://driver.gd" id="1_driver"]\n\n'
            '[sub_resource type="BoxMesh" id="box"]\n\n'
            '[sub_resource type="BoxMesh" id="wall"]\nsize = Vector3(3, 3, 0.2)\n\n'
            f'[node name="Yard" type="Node3D"]\nscript = ExtResource("1_driver")\n{flags}\n'
            '[node name="Camera" type="Camera3D" parent="."]\n'
            f'transform = Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, {camera_z})\nfar = 60.0\ncurrent = true\n\n'
            '[node name="Hero" type="Node3D" parent="."]\n\n'
            '[node name="Model" type="Node3D" parent="Hero"]\n\n'
            '[node name="Body" type="MeshInstance3D" parent="Hero/Model"]\nmesh = SubResource("box")\n\n'
            '[node name="Limb" type="Node3D" parent="Hero/Model"]\n\n'
            '[node name="Player" type="AnimationPlayer" parent="Hero/Model"]\n\n'
            '[node name="Marker" type="Node3D" parent="."]\n\n')
    for name, x, present in (("Wall", 0, wall), ("Screen", 20, screen)):
        if present:
            text += (f'[node name="{name}" type="MeshInstance3D" parent="."]\n'
                     f'transform = Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, {x}, 0, 2)\nmesh = SubResource("wall")\n\n')
    return text


SCENES = {
    "good.tscn": _scene(),
    "turned.tscn": _scene(flags="turned = true\n"),
    "pinned.tscn": _scene(flags="keep_walking = true\n"),
    "walled.tscn": _scene(wall=True),
    "swapped.tscn": _scene(flags="swap_walls = true\n", wall=True, screen=True),
    # Front face 0.6 m from the camera at the start: taller than the 360 px view.
    "close.tscn": _scene(camera_z=1.1),
}


def _motion(axis: str | None = "-z", nodes=(MODEL, PLAYER), at=MOTION_AT) -> dict:
    request = {"at": list(at), "nodes": list(nodes)}
    if axis is not None:
        request["forward_axis"] = axis
    return request


def _view(nodes=(SUBJECT,), at=VIEW_AT, clearance=True) -> dict:
    request = {"at": list(at), "nodes": list(nodes)}
    if clearance is not None:
        request["clearance"] = clearance
    return request


def _movement(**changes) -> dict:
    return {"model": MODEL, "player": PLAYER, "walk": WALK, "idle": IDLE, **changes}


def _codes(report: dict) -> set:
    return {f["code"] for f in report["findings"]}


def _occluded(rows: list, subject: str) -> list[dict]:
    """The occlusion evidence the raw views call for: one entry per majority-blocked view."""
    expected, first, streak = [], 0, 0
    for row in rows:
        view = next(o for o in row["objects"] if o["node"] == subject)
        if view.get("blocked", 0) * 2 <= view.get("samples", 0):
            streak = 0
            continue
        first, streak = (first if streak else row["frame"]), streak + 1
        expected.append({"frame": row["frame"], "blocked": view["blocked"], "samples": view["samples"],
                         "blockers": view["blockers"], "first_frame": first, "consecutive_samples": streak})
    return expected


def check_checks_3d(cfg: rah_build.Config, tmp: Path) -> None:
    from .protocol import protocol_error_code, protocol_snapshot

    project = fresh_fixture(tmp, "checks3d-project")
    for old in project.glob("main.*"):
        old.unlink()
    for name, text in {"project.godot": PROJECT, "driver.gd": DRIVER, **SCENES}.items():
        (project / name).write_text(text, encoding="utf-8", newline="\n")
    client = start_client(cfg, project, tmp / "checks3d-data", "checks3d")

    def run(scene, checks, motion=None, view=None):
        """One run. Returns (checks_3d or None, data) after checking the raw samples and shape."""
        args = {"scene": "res://" + scene, "duration": 2}
        args.update({k: v for k, v in (("motion_3d", motion), ("view_3d", view), ("checks_3d", checks)) if v is not None})
        what = scene + " " + "+".join(sorted(checks or {})) + ": "
        data = addons_call(client, "game_run", args)
        addons_require(data.get("exit_code") == 0 and not data.get("errors") and data.get("ended_by") == "duration",
                       what + "run failed")
        # Raw samples stay, one row per requested time, whatever the checks conclude.
        for key, request in (("motion_3d", motion), ("views_3d", view)):
            rows = data.get(key)
            if request is None:
                addons_require(rows is None, what + key + " present without its sampler")
                continue
            addons_require(isinstance(rows, list) and [r.get("frame") for r in rows] == [round(t * 60) for t in request["at"]]
                           and all(r.get("status") == "ok" and isinstance(r.get("objects"), list)
                                   and [o.get("node") for o in r["objects"]] == request["nodes"] for r in rows),
                           what + key + " raw samples missing or reshaped")
        report = data.get("checks_3d")
        if checks is None:
            addons_require("checks_3d" not in data, what + "checks_3d present without a request")
            return None, data
        addons_require(isinstance(report, dict) and set(report) == {"passed", *checks} and type(report["passed"]) is bool,
                       what + "checks_3d keys differ, got " + repr(report)[:160])
        for name in checks:
            entry = report[name]
            addons_require(isinstance(entry, dict) and set(entry) == {"status", "findings"} and entry["status"] in STATUSES
                           and isinstance(entry["findings"], list), what + name + " report shape differs")
            for finding in entry["findings"]:
                keys = OCCLUDED_KEYS if name == "camera" and finding.get("code") == "occluded" else FINDING_KEYS
                addons_require(isinstance(finding, dict) and set(finding) == keys
                               and all(type(finding[k]) is str and finding[k] for k in ("code", "node", "message"))
                               and type(finding["frame"]) is int, what + name + " finding shape differs " + repr(finding)[:160])
            # A pass has nothing to report; anything else says why.
            addons_require((entry["status"] == "passed") == (entry["findings"] == []),
                           what + name + " status disagrees with its findings " + repr(entry)[:200])
        if "camera" in checks:
            got = [{k: f[k] for k in OCCLUDED_KEYS - {"code", "node", "message"}}
                   for f in report["camera"]["findings"] if f["code"] == "occluded"]
            addons_require(got == _occluded(data["views_3d"], checks["camera"]["subject"]),
                           what + "occluded findings disagree with the raw views " + repr(got)[:300])
        addons_require(report["passed"] is all(report[name]["status"] == "passed" for name in checks),
                       what + "passed disagrees with the check statuses")
        return report, data

    def expect(report, name, status, code=None, node=None):
        entry = report[name]
        addons_require(entry["status"] == status, f"{name} status is {entry['status']}, expected {status}: "
                       + repr(entry["findings"])[:240])
        if code is not None:
            addons_require(any(f["code"] == code and (node is None or f["node"] == node) for f in entry["findings"]),
                           f"{name} lacks {code}" + (f" on {node}" if node else "") + ": " + repr(entry["findings"])[:240])

    both = {"movement": _movement(), "camera": {"subject": SUBJECT}}

    try:
        initialize(client)
        root = Path(addons_call(client, "host_info")["project"]["path"])
        tools = client.request("tools/list")["result"]["tools"]
        schema = next(t["inputSchema"] for t in tools if t["name"] == "game_run")["properties"].get("checks_3d")
        template = next(t["inputSchema"] for t in tools if t["name"] == "game_run_template")
        addons_require("checks_3d" not in template["properties"], "template must not accept sandbox checks")
        addons_require(isinstance(schema, dict) and schema.get("type") == "object" and not schema.get("required")
                       and set(schema.get("properties", {})) == {"movement", "camera", "pursuit"}
                       and schema.get("additionalProperties") is False, "checks_3d schema differs")

        def strict(node, keys, what, optional=frozenset()):
            addons_require(isinstance(node, dict) and node.get("type") == "object" and set(node.get("properties", {})) == keys | optional
                           and set(node.get("required", [])) == keys and node.get("additionalProperties") is False,
                           "checks_3d." + what + " schema does not require exactly " + ", ".join(sorted(keys)))

        parts = schema["properties"]
        strict(parts["movement"], {"model", "player", "walk", "idle"}, "movement")
        strict(parts["camera"], {"subject"}, "camera")
        strict(parts["pursuit"], {"target", "reach", "actors"}, "pursuit", {"hits"})
        addons_require(parts["pursuit"]["properties"]["hits"].get("type") == "string", "pursuit.hits schema differs")
        strict(parts["pursuit"]["properties"]["actors"].get("items"), {"body", "agent"}, "pursuit.actors[]")

        # Omitted: samplers alone report no checks_3d at all.
        run("good.tscn", None, _motion(), _view())

        # Both together on the good walk.
        report, data = run("good.tscn", both, _motion(), _view())
        expect(report, "movement", "passed")
        expect(report, "camera", "passed")
        addons_require(report["passed"] is True, "good walk did not pass both checks")
        clips = [next(o for o in r["objects"] if o["node"] == PLAYER).get("animation") for r in data["motion_3d"]]
        addons_require(clips[1:4] == [WALK] * 3 and clips[4:] == [IDLE] * 4, "fixture clips differ, got " + repr(clips))

        # Each check alone leaves the other key out.
        report, _ = run("good.tscn", {"movement": _movement()}, _motion())
        expect(report, "movement", "passed")
        report, _ = run("good.tscn", {"camera": {"subject": SUBJECT}}, view=_view())
        expect(report, "camera", "passed")
        # Extra sampled nodes and an unused sampler do not disturb a check.
        report, _ = run("good.tscn", {"camera": {"subject": SUBJECT}}, _motion(None, [MODEL]), _view([SUBJECT, "Marker"]))
        expect(report, "camera", "passed")

        # Reversed model: travel is backward for -z and correct once +z is declared as the front.
        report, _ = run("turned.tscn", both, _motion(), _view())
        expect(report, "movement", "failed", "backward_travel", MODEL)
        expect(report, "camera", "passed")
        addons_require(report["passed"] is False and "walking_at_rest" not in _codes(report["movement"]),
                       "reversed model findings differ")
        report, _ = run("turned.tscn", {"movement": _movement()}, _motion("+z"))
        expect(report, "movement", "passed")
        report, _ = run("good.tscn", {"movement": _movement()}, _motion("+z"))
        expect(report, "movement", "failed", "backward_travel", MODEL)

        # The walk clip keeps playing after the hero stops.
        report, _ = run("pinned.tscn", both, _motion(), _view())
        expect(report, "movement", "failed", "walking_at_rest", PLAYER)
        expect(report, "camera", "passed")
        addons_require("backward_travel" not in _codes(report["movement"]), "pinned walk reported as backward")
        # Clip names are the caller's: the same good walk fails when they are swapped.
        report, _ = run("good.tscn", {"movement": _movement(walk=IDLE, idle=WALK)}, _motion())
        expect(report, "movement", "failed")

        # A wall in the sight line, then a camera close enough to fill the view.
        report, _ = run("walled.tscn", both, _motion(), _view())
        expect(report, "movement", "passed")
        expect(report, "camera", "failed", "occluded", SUBJECT)
        addons_require(report["passed"] is False and "screen_filled" not in _codes(report["camera"]),
                       "walled camera findings differ")

        def streaks(report):
            return [(f["frame"], f["first_frame"], f["consecutive_samples"], f["blockers"])
                    for f in report["camera"]["findings"] if f["code"] == "occluded"]

        addons_require(streaks(report) == [(f, 0, n, ["Wall"]) for n, f in enumerate((0, 30, 90, 120), 1)],
                       "walled streak differs " + repr(streaks(report)))
        # Another blocker keeps the streak going. A view with a minority of blocked lines ends it.
        report, data = run("swapped.tscn", {"camera": {"subject": SUBJECT}}, view=_view(at=[0, 0.5, 1, 1.5, 2]))
        expect(report, "camera", "failed", "occluded", SUBJECT)
        middle = data["views_3d"][2]["objects"][0]
        addons_require(0 < middle["blocked"] * 2 < middle["samples"], "swapped middle view is not partly blocked " + repr(middle)[:240])
        addons_require(streaks(report) == [(0, 0, 1, ["Wall"]), (30, 0, 2, ["Screen"]), (90, 90, 1, ["Wall"]), (120, 90, 2, ["Wall"])],
                       "swapped streaks differ " + repr(streaks(report)))
        report, _ = run("close.tscn", both, _motion(), _view())
        expect(report, "movement", "passed")
        expect(report, "camera", "failed", "screen_filled", SUBJECT)
        addons_require("occluded" not in _codes(report["camera"]), "close camera reported as occluded")

        # Missing evidence is incomplete, never a pass or a failure.
        report, _ = run("good.tscn", {"movement": _movement(model="Hero/Ghost")}, _motion(nodes=["Hero/Ghost", PLAYER]))
        expect(report, "movement", "incomplete")
        report, _ = run("good.tscn", {"movement": _movement(player="Marker")}, _motion(nodes=[MODEL, "Marker"]))
        expect(report, "movement", "incomplete")
        report, _ = run("good.tscn", {"movement": _movement(), "camera": {"subject": "Marker"}},
                        _motion(), _view([SUBJECT, "Marker"]))
        expect(report, "movement", "passed")
        expect(report, "camera", "incomplete")
        addons_require(report["passed"] is False, "incomplete camera evidence passed")

        before = protocol_snapshot(root)
        move, cam = {"movement": _movement()}, {"camera": {"subject": SUBJECT}}
        long_at = [0, 0.5, 1]
        bad = [
            # Missing samplers.
            dict(checks_3d={}), dict(checks_3d=move), dict(checks_3d=cam), dict(checks_3d=move, view_3d=_view()),
            dict(checks_3d=cam, motion_3d=_motion()), dict(checks_3d=both, motion_3d=_motion()),
            dict(checks_3d=both, view_3d=_view()),
            # Missing, empty, mistyped and unknown fields.
            *[dict(checks_3d={"movement": {k: v for k, v in _movement().items() if k != drop}}, motion_3d=_motion())
              for drop in ("model", "player", "walk", "idle")],
            dict(checks_3d={"camera": {}}, view_3d=_view()),
            dict(checks_3d={"movement": _movement(extra=1)}, motion_3d=_motion()),
            dict(checks_3d={"camera": {"subject": SUBJECT, "extra": 1}}, view_3d=_view()),
            dict(checks_3d={**move, "extra": {}}, motion_3d=_motion()),
            dict(checks_3d={"movement": True}, motion_3d=_motion()),
            dict(checks_3d=[move], motion_3d=_motion()),
            dict(checks_3d={"movement": _movement(walk=7)}, motion_3d=_motion()),
            dict(checks_3d={"camera": {"subject": 3}}, view_3d=_view()),
            dict(checks_3d={"movement": _movement(walk="")}, motion_3d=_motion()),
            dict(checks_3d={"movement": _movement(idle="")}, motion_3d=_motion()),
            dict(checks_3d={"movement": _movement(idle=WALK)}, motion_3d=_motion()),
            # Forward axis is required and only +-z.
            dict(checks_3d=move, motion_3d=_motion(None)), dict(checks_3d=move, motion_3d=_motion("x")),
            # Referenced nodes must be sampled.
            dict(checks_3d=move, motion_3d=_motion(nodes=[MODEL])), dict(checks_3d=move, motion_3d=_motion(nodes=[PLAYER])),
            dict(checks_3d=cam, view_3d=_view(["Marker"])), dict(checks_3d=cam, view_3d={"at": VIEW_AT, "clearance": True}),
            # Fewer than three distinct sample frames.
            dict(checks_3d=move, motion_3d=_motion(at=[0, 2])), dict(checks_3d=move, motion_3d=_motion(at=[1])),
            dict(checks_3d=cam, view_3d=_view(at=[0, 2])), dict(checks_3d=both, motion_3d=_motion(), view_3d=_view(at=[0.5, 1.5])),
            dict(checks_3d=both, motion_3d=_motion(at=[0.5, 1.5]), view_3d=_view()),
            # Clearance must be on.
            dict(checks_3d=cam, view_3d=_view(clearance=None)), dict(checks_3d=cam, view_3d=_view(clearance=False)),
            # Invalid node paths, also when the sampler is handed the same path.
            *[dict(checks_3d={"movement": _movement(model=path)}, motion_3d=_motion(nodes=[path or MODEL, PLAYER]))
              for path in ("", "/Yard/Hero/Model", "Hero/../Hero/Model", "%Model", "Hero/Model:position")],
            *[dict(checks_3d={"camera": {"subject": path}}, view_3d=_view([path or SUBJECT]))
              for path in ("", "/Yard/Hero/Model/Body", "Hero/../Hero/Model/Body", "%Body")],
            # Only a single noninteractive duration run.
            dict(checks_3d=both, motion_3d=_motion(), view_3d=_view(), until={"scene_changed": True}),
            dict(checks_3d=move, motion_3d=_motion(), until={"path": "Yard.frames", "op": ">=", "value": 30}),
            dict(checks_3d=cam, view_3d=_view(), until={"signal": "Hero/Model/Player:animation_finished"}),
            dict(checks_3d=both, motion_3d=_motion(), view_3d=_view(), instances=["a", "b"]),
            dict(checks_3d=move, motion_3d=_motion(), interactive="start"),
            dict(checks_3d=cam, view_3d=_view(at=long_at), interactive="start", duration=1),
        ]
        for extra in bad:
            reply = client.request("tools/call", {"name": "game_run",
                                                  "arguments": {"scene": "res://good.tscn", "duration": 2, **extra}})
            code = reply.get("error", {}).get("code") or protocol_error_code(reply.get("result", {}))
            addons_require(code in (-32602, "bad_argument"), "checks_3d argument not refused: " + repr(extra)[:200])
        addons_require(protocol_snapshot(root) == before, "checks_3d refusals changed the project")
    finally:
        client.close()
