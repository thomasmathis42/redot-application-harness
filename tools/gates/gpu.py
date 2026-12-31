"""GPU mode gate: hidden-window observer, taskbar check, screenshots and mode switching."""

from __future__ import annotations

from ctypes import wintypes
from pathlib import Path
import ctypes
import shutil
import subprocess
import time

import rah_build  # noqa: E402

from .common import MCPClient, ProcessJob, REPO, initialize, record, start_client
from .playtest import MOUSE_SAMPLES, mouse_plan, pointer_matches, pointer_plan
from .addons import AddonsFailure, addons_call, addons_request, addons_require
from .assets import animated_glb, textured_glb, upload_asset

GPU_PIXEL_TOLERANCE = 2


def gpu_fixture_color(frame: int) -> tuple[int, int, int]:
    """Background color of tests/fixtures/playtest/frames.tscn after physics frame `frame`."""
    return ((frame * 53) % 200 + 40, (frame * 91) % 200 + 40, (frame * 17) % 200 + 40)


def gpu_fixture_marker_x(frame: int) -> int:
    """Left edge of the fixture's 24x24 white marker (top edge 160) after physics frame `frame`."""
    return (frame * 9) % 560


def gpu_close(color, expected) -> bool:
    return all(abs(a - b) <= GPU_PIXEL_TOLERANCE for a, b in zip(color, expected))


def gpu_frame_problems(rows: list[dict], images: list[dict]) -> list[str]:
    """Check that each capture shows exactly the pixels of its own physics frame."""
    import rah_gpu

    problems = []
    for index, (row, image) in enumerate(zip(rows, images)):
        frame = row["frame"]
        if (image["width"], image["height"]) != (640, 360):
            problems.append(f"capture {index} has the wrong size")
            continue
        if not gpu_close(rah_gpu.pixel(image, 630, 350), gpu_fixture_color(frame)):
            problems.append(f"capture {index} (frame {frame}) background differs from its frame")
        left = gpu_fixture_marker_x(frame)
        # Inside both edges the marker is white; just outside both it is background, so a marker
        # that is a frame early or late (nine pixels per frame) is caught.
        if not all(gpu_close(rah_gpu.pixel(image, x, 172), (255, 255, 255)) for x in (left + 1, left + 12, left + 22)) or                 not all(gpu_close(rah_gpu.pixel(image, x, 172), gpu_fixture_color(frame)) for x in (left - 3, left + 27) if 0 <= x < 640):
            problems.append(f"capture {index} (frame {frame}) lacks the marker at its frame position")
        for other in rows:
            if other is row:
                continue
            x = gpu_fixture_marker_x(other["frame"])
            if abs(x - left) >= 24 and not gpu_close(rah_gpu.pixel(image, x + 12, 172), gpu_fixture_color(frame)):
                problems.append(f"capture {index} (frame {frame}) shows the marker of frame {other['frame']}")
    hashes = [image["sha256"] for image in images]
    if len(set(hashes)) != len(hashes):
        problems.append("captures of different frames are identical")
    return list(dict.fromkeys(problems))


def gpu_make_junction(link: Path, target: Path) -> None:
    done = subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(target)], capture_output=True)
    addons_require(done.returncode == 0, "junction creation failed")


def gpu_remove_junction(link: Path) -> None:
    subprocess.run(["cmd", "/c", "rmdir", str(link)], capture_output=True)


def gpu_kill(pid: int) -> None:
    """Terminate a process at once (taskkill takes over a second to start)."""
    api = ctypes.WinDLL("kernel32", use_last_error=True)
    api.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    api.OpenProcess.restype = wintypes.HANDLE
    api.TerminateProcess.argtypes = [wintypes.HANDLE, wintypes.UINT]
    api.CloseHandle.argtypes = [wintypes.HANDLE]
    handle = api.OpenProcess(0x0001, False, int(pid))  # PROCESS_TERMINATE
    addons_require(bool(handle), "sandbox process could not be opened")
    try:
        addons_require(bool(api.TerminateProcess(handle, 1)), "sandbox process could not be terminated")
    finally:
        api.CloseHandle(handle)


def gpu_command_line(pid: int) -> str:
    done = subprocess.run(["powershell", "-NoProfile", "-NonInteractive", "-Command",
                           f"(Get-CimInstance Win32_Process -Filter 'ProcessId={int(pid)}').CommandLine"],
                          capture_output=True, text=True, timeout=120)
    return done.stdout if done.returncode == 0 else ""


def gpu_launch(cmd: list[str]):
    """Start a self-test helper in its own job; returns (process, job handle, close)."""
    job = ProcessJob()
    proc = job.start(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def close() -> None:
        try:
            job.close()
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.wait()
    return proc, job.handle, close


def gpu_run(client: MCPClient, args: dict, *, quiet: bool = True) -> dict:
    result = addons_call(client, "game_run", args)
    if quiet:
        addons_require(result.get("exit_code") == 0 and result.get("errors") == [] and result.get("warnings") == [],
                       "GPU game exit or diagnostics differ")
        addons_require(result.get("focus") is False, "GPU game window had focus")
    return result


def gpu_captures(result: dict, workspace: Path, root: Path) -> tuple[list[dict], list[dict]]:
    import rah_gpu

    rows = result.get("screenshots", [])
    images = []
    for row in rows:
        path = Path(row["path"]).resolve()
        addons_require(not path.is_relative_to(workspace) and path.is_relative_to(root.resolve()), "screenshot location differs")
        image = rah_gpu.decode_png(path)
        addons_require((row["width"], row["height"], row["sha256"]) == (image["width"], image["height"], image["sha256"]),
                       "screenshot metadata differs")
        images.append(image)
    return rows, images


def gpu_shader_write(client: MCPClient, workspace: Path, root: Path) -> None:
    """Render the same material before and after replacing its external shader."""
    import rah_gpu

    shader, material, scene = "res://tint.gdshader", "res://tint.tres", "res://tint.tscn"
    code = "shader_type canvas_item;\nvoid fragment() { COLOR = vec4(1.0, 0.0, 0.0, 1.0); }\n"
    receipt = addons_call(client, "shader_write", {"path": shader, "source": code})
    addons_call(client, "resource_create", {"path": material, "class": "ShaderMaterial",
                                            "properties": {"shader": {"resource": shader}}})
    panel = {"type": "ColorRect", "name": "Panel", "properties": {"material": {"resource": material},
             "offset_right": 80, "offset_bottom": 80}}
    addons_call(client, "scene_build", {"path": scene, "nodes": [panel]})

    def pixel():
        run = gpu_run(client, {"scene": scene, "duration": 0.4, "screenshots": {"at": [0.3]}})
        _, images = gpu_captures(run, workspace, root)
        return rah_gpu.pixel(images[0], 32, 32)

    addons_require(gpu_close(pixel(), (255, 0, 0)), "new shader did not render red")
    changed = addons_call(client, "shader_write", {"path": shader, "expected_sha256": receipt["sha256"],
                                                   "source": code.replace("1.0, 0.0, 0.0", "0.0, 1.0, 0.0")})
    addons_require(gpu_close(pixel(), (0, 255, 0)), "replacement shader did not render green")
    addons_call(client, "transaction_revert", {"id": changed["transaction"]["id"]})
    addons_require(gpu_close(pixel(), (255, 0, 0)), "reverted shader did not render red")


def gpu_textured_model(client: MCPClient, workspace: Path, root: Path) -> None:
    """An imported GLB keeps its embedded albedo texture: red at the center, background beside it."""
    import rah_gpu

    model, scene = "res://triangle.glb", "res://model.tscn"
    upload_asset(client, model, textured_glb())
    addons_call(client, "scene_build", {"path": scene, "nodes": [
        {"name": "World", "type": "Node3D"}, {"name": "Model", "instance": model},
        {"name": "Camera", "type": "Camera3D",
         "properties": {"position": {"type": "Vector3", "text": "Vector3(0, 0, 2)"}}},
        # The default light points down -Z, straight at the triangle's front face.
        {"name": "Light", "type": "DirectionalLight3D"}]})
    run = gpu_run(client, {"scene": scene, "duration": 0.4, "screenshots": {"at": [0.3]}})
    _, images = gpu_captures(run, workspace, root)

    def red(x: int, y: int) -> bool:
        r, g, b = rah_gpu.pixel(images[0], x, y)[:3]
        return r > 150 and g < 60 and b < 60

    # An untextured import renders white, a missing instance renders only the background.
    addons_require(len(images) == 1 and red(320, 180), "imported GLB texture did not render red")
    addons_require(not red(2, 2), "imported GLB scene has no background")


def gpu_skinned_slide(client: MCPClient, workspace: Path, root: Path) -> None:
    """A copied library clip deforms a two-bone mesh with a sliding tip and fixed base."""
    import rah_gpu

    model, scene = "res://slide.glb", "res://slide.tscn"
    upload_asset(client, model, animated_glb())
    addons_call(client, "scene_build", {"path": scene, "nodes": [
        {"name": "World", "type": "Node3D"}, {"name": "Model", "instance": model},
        {"name": "Player", "type": "AnimationPlayer", "properties": {"autoplay": "moves/Slide"}},
        {"name": "Camera", "type": "Camera3D",
         "properties": {"position": {"type": "Vector3", "text": "Vector3(0, 1, 5)"}}},
        {"name": "Light", "type": "DirectionalLight3D"}]})
    addons_call(client, "animation_library_import", {"scene": scene, "player": "Player",
                                                     "source": "Model/AnimationPlayer", "library": "moves"})
    run = gpu_run(client, {"scene": scene, "duration": 1.6, "screenshots": {"at": [0.05, 0.5, 1.4]}})
    _, images = gpu_captures(run, workspace, root)
    addons_require(len(images) == 3, "skinned slide capture count differs")

    def red(image: dict, x: int, y: int) -> bool:
        r, g, b = rah_gpu.pixel(image, x, y)[:3]
        return r > 150 and g < 60 and b < 60

    def bands(image: dict) -> tuple[float, float]:
        """Mean red x near the top and bottom edges of the red silhouette."""
        hits = [(x, y) for y in range(0, image["height"], 2) for x in range(0, image["width"], 2) if red(image, x, y)]
        addons_require(len(hits) > 50, "skinned mesh did not render red")
        top, bottom = min(y for _, y in hits), max(y for _, y in hits)
        band = max((bottom - top) // 8, 2)
        upper = [x for x, y in hits if y <= top + band]
        lower = [x for x, y in hits if y >= bottom - band]
        addons_require(upper and lower, "skinned mesh bands are empty")
        return sum(upper) / len(upper), sum(lower) / len(lower)

    (up0, low0), (up1, low1), (up2, low2) = (bands(image) for image in images)
    # Rigid motion would shift both bands; skinning moves only the tip-weighted upper vertices.
    addons_require(up1 - up0 > 20, "skinned tip did not slide toward +X mid clip")
    addons_require(abs(low1 - low0) < 6 and abs(low2 - low0) < 6, "skinned base moved with the tip")
    addons_require(abs(up2 - up0) < 8, "skinned tip did not return after the clip")
    addons_require((up1 - up0) - (low1 - low0) > 15, "slide looks rigid rather than skinned")


def gpu_look_at_3d(client: MCPClient, workspace: Path, root: Path) -> None:
    """node_look_at_3d centers an off-axis lit box; material, light, background and reverts show in pixels."""
    import rah_gpu

    scene, box, material, sky = "res://aim.tscn", "res://aim_box.tres", "res://aim_material.tres", "res://aim_sky.tres"
    target = [2, 0.5, -1]

    def typed(kind: str, *values) -> dict:
        return {"type": kind, "text": f"{kind}({', '.join(str(value) for value in values)})"}

    # Explicit ambient light keeps the unlit box visible and independent of the background color.
    addons_call(client, "resource_create_many", {"resources": [
        {"path": box, "class": "BoxMesh"},
        {"path": material, "class": "StandardMaterial3D", "properties": {"albedo_color": typed("Color", 0.1, 0.8, 0.15, 1)}},
        {"path": sky, "class": "Environment", "properties": {
            "background_mode": 1, "background_color": typed("Color", 0.1, 0.15, 0.7, 1), "ambient_light_source": 2,
            "ambient_light_color": typed("Color", 1, 1, 1, 1), "ambient_light_energy": 0.2}}]})
    addons_call(client, "scene_build", {"path": scene, "nodes": [
        {"name": "World", "type": "Node3D"},
        {"name": "Box", "type": "MeshInstance3D", "properties": {
            "mesh": {"resource": box}, "material_override": {"resource": material}, "position": typed("Vector3", *target)}},
        # Unrotated, the camera looks down -Z and sees the box right of and below the center.
        {"name": "Camera", "type": "Camera3D", "properties": {"position": typed("Vector3", -2, 3, 5)}},
        {"name": "Light", "type": "DirectionalLight3D", "properties": {
            "position": typed("Vector3", 0, 4, 6), "rotation": typed("Vector3", 0, 3.14159, 0)}},
        {"name": "Sky", "type": "WorldEnvironment", "properties": {"environment": {"resource": sky}}}]})

    def leads(color, channel: int) -> bool:
        return all(color[channel] > color[other] + 40 for other in range(3) if other != channel)

    def view() -> dict:
        """Center and corner colors, plus the count and centroid of green (box) pixels."""
        run = gpu_run(client, {"scene": scene, "duration": 0.4, "screenshots": {"at": [0.3]}})
        _, images = gpu_captures(run, workspace, root)
        addons_require(len(images) == 1 and (images[0]["width"], images[0]["height"]) == (640, 360),
                       "look-at capture count or size differs")
        image = images[0]
        hits = [(x, y) for y in range(360) for x in range(640) if leads(rah_gpu.pixel(image, x, y), 1)]
        count = len(hits)
        return {"center": rah_gpu.pixel(image, 320, 180), "corner": rah_gpu.pixel(image, 4, 4), "count": count,
                "x": sum(x for x, _ in hits) / count if count else -1, "y": sum(y for _, y in hits) / count if count else -1}

    def centered(shot: dict) -> bool:
        return shot["count"] > 200 and abs(shot["x"] - 320) < 24 and abs(shot["y"] - 180) < 24

    def unaimed(shot: dict) -> bool:
        return shot["count"] > 200 and shot["x"] > 380 and shot["y"] > 220 and leads(shot["center"], 2)

    def revert(receipt: dict) -> None:
        addons_call(client, "transaction_revert", {"id": receipt["transaction"]["id"]})

    before = view()
    addons_require(leads(before["corner"], 2), "environment background did not render blue")
    addons_require(unaimed(before), "unaimed camera did not see the box off center over the background")
    camera = {"scene": scene, "node": "Camera", "target": target}
    aim = addons_call(client, "node_look_at_3d", camera)
    away = view()
    addons_require(centered(away), "camera did not center the ambient-lit box")
    revert(aim)
    addons_require(unaimed(view()), "reverted aim still centered the box")
    addons_call(client, "node_look_at_3d", camera)
    addons_call(client, "node_look_at_3d", {"scene": scene, "node": "Light", "target": target, "up": [0, 1, 0]})
    lit = view()
    addons_require(lit["center"][1] > away["center"][1] + 30, "aiming the light did not brighten the box")
    addons_require(centered(lit) and leads(lit["center"], 1), "aimed camera did not center the green box")
    addons_require(leads(lit["corner"], 2), "aimed camera lost the environment background")
    dark = addons_call(client, "node_set_property", {"scene": scene, "node": "Light", "property": "visible", "value": False})
    unlit = view()
    addons_require(centered(unlit) and lit["center"][1] > unlit["center"][1] + 30, "hiding the light did not darken the box")
    addons_require(max(abs(a - b) for a, b in zip(lit["corner"], unlit["corner"])) <= 8, "hiding the light changed the background")
    revert(dark)
    paint = addons_call(client, "resource_set_property", {"path": material, "property": "albedo_color",
                                                           "value": typed("Color", 0.85, 0.1, 0.1, 1)})
    dusk = addons_call(client, "resource_set_property", {"path": sky, "property": "background_color",
                                                          "value": typed("Color", 0.75, 0.7, 0.05, 1)})
    edited = view()
    addons_require(leads(edited["center"], 0) and edited["count"] == 0, "material edit did not turn the box red")
    addons_require(min(edited["corner"][:2]) > edited["corner"][2] + 40, "environment edit did not turn the background yellow")
    revert(dusk)
    revert(paint)
    restored = view()
    addons_require(centered(restored) and leads(restored["corner"], 2)
                   and all(max(abs(a - b) for a, b in zip(restored[key], lit[key])) <= 8 for key in ("center", "corner")),
                   "reverted light, material or environment did not restore the lit view")


def gpu_view_3d(client: MCPClient, workspace: Path, root: Path) -> None:
    """game_run view_3d bounds, occlusion, framing and picks agree with the pixels of unshaded colored boxes."""
    import math
    import rah_gpu

    scene, sky = "res://view.tscn", "res://view_sky.tres"
    eye, fov = 5.0, 75.0
    focal = 180 / math.tan(math.radians(fov / 2))  # Pixels per unit of x/depth at 640x360, keep-height.
    target, other = (1.2, 0.6, 0.0), (-1.5, -0.5, 0.0)
    # The hidden blocker sits between the camera and the target and covers its whole silhouette.
    covering, beside = (0.75, 0.4, 2.0), (1.42, 0.4, 2.0)
    colors = {"Target": 0, "Other": 1, "Blocker": 2}

    def typed(kind: str, *values) -> dict:
        return {"type": kind, "text": f"{kind}({', '.join(str(value) for value in values)})"}

    def paint(name: str, channel: int) -> dict:
        color = [0.0, 0.0, 0.0, 1.0]
        color[channel] = 1.0
        # Unshaded, so every visible face has the same color without any light.
        return {"path": f"res://view_{name}.tres", "class": "StandardMaterial3D",
                "properties": {"albedo_color": typed("Color", *color), "shading_mode": 0}}

    def box(name: str, mesh: str, position, **extra) -> dict:
        return {"name": name, "type": "MeshInstance3D", "properties": dict({
            "mesh": {"resource": mesh}, "material_override": {"resource": f"res://view_{name.lower()}.tres"},
            "position": typed("Vector3", *position)}, **extra)}

    addons_call(client, "resource_create_many", {"resources": [
        {"path": "res://view_box.tres", "class": "BoxMesh"},
        {"path": "res://view_slab.tres", "class": "BoxMesh", "properties": {"size": typed("Vector3", 1.6, 1.6, 0.2)}},
        paint("target", 0), paint("other", 1), paint("blocker", 2),
        {"path": sky, "class": "Environment", "properties": {
            "background_mode": 1, "background_color": typed("Color", 0.2, 0.2, 0.2, 1)}}]})
    # No collision shapes anywhere: occlusion and picks must come from the mesh geometry.
    addons_call(client, "scene_build", {"path": scene, "nodes": [
        {"name": "World", "type": "Node3D"},
        box("Target", "res://view_box.tres", target), box("Other", "res://view_box.tres", other),
        box("Blocker", "res://view_slab.tres", covering, visible=False),
        {"name": "Camera", "type": "Camera3D", "properties": {"position": typed("Vector3", 0, 0, eye), "fov": fov, "far": 60.0}},
        {"name": "Sky", "type": "WorldEnvironment", "properties": {"environment": {"resource": sky}}}]})

    def screen(x: float, y: float, z: float) -> list[int]:
        scale = focal / (eye - z)
        return [round(320 + x * scale), round(180 - y * scale)]

    def world(point, z: float) -> tuple[float, float, float]:
        """Where the camera ray through a screen point crosses the plane at depth z."""
        depth = eye - z
        return ((point[0] - 320) / focal * depth, -(point[1] - 180) / focal * depth, z)

    on_target, on_other = screen(*target), screen(*other)
    points = [on_target, on_other, [20, 20], [700, 180]]

    def leads(color, channel: int) -> bool:
        return all(color[channel] > color[rest] + 80 for rest in range(3) if rest != channel)

    def shown(image: dict, point) -> str:
        """Name of the box whose color fills the 5x5 pixels around a point, or "" for the background."""
        seen = set()
        for dy in (-2, 0, 2):
            for dx in (-2, 0, 2):
                color = rah_gpu.pixel(image, point[0] + dx, point[1] + dy)
                seen.add(next((name for name, channel in colors.items() if leads(color, channel)), ""))
        addons_require(len(seen) == 1, "view_3d pick point is not inside one solid color")
        return seen.pop()

    def look(clearance: bool = False) -> dict:
        run = gpu_run(client, {"scene": scene, "duration": 0.4, "screenshots": {"at": [0.3]},
                               "view_3d": dict({"at": [0.3], "nodes": ["Target", "Other"], "points": points},
                                               **({"clearance": True} if clearance else {}))})
        rows, images = gpu_captures(run, workspace, root)
        views = run.get("views_3d")
        addons_require(len(images) == 1 and isinstance(views, list) and len(views) == 1, "view_3d or capture count differs")
        view, image = views[0], images[0]
        addons_require(view.get("status") == "ok" and view.get("camera") == "Camera" and view.get("size") == [640, 360]
                       and (image["width"], image["height"]) == (640, 360), "view_3d status, camera or size differs")
        moment = view.get("t")
        addons_require(view.get("frame") == rows[0]["frame"] and type(moment) in (int, float)
                       and abs(moment - rows[0].get("t", moment)) < 1e-6, "view_3d and screenshot frames differ")
        objects = view.get("objects", [])
        addons_require(view.get("camera_clip_risks") == [], "ordinary foreground occlusion flagged as camera clipping")
        addons_require([entry.get("node") for entry in objects] == ["Target", "Other"]
                       and all(entry.get("status") == "in_view" and entry.get("clipped") is False
                               and entry.get("samples") == 9 for entry in objects), "view_3d object rows differ")
        addons_require(("clearance" in view) is clearance
                       and all((key in entry) is clearance for entry in objects for key in ("bounds_fraction", "framing")),
                       "view_3d clearance or framing presence differs from the request")
        picks = view.get("picks", [])
        addons_require([pick.get("point") for pick in picks] == points, "view_3d pick points differ")
        red = [(x, y) for y in range(360) for x in range(640) if leads(rah_gpu.pixel(image, x, y), 0)]
        return {"image": image, "target": objects[0], "other": objects[1], "picks": picks, "red": red}

    def red_bounds(red: list) -> list[int]:
        xs, ys = [x for x, _ in red], [y for _, y in red]
        return [min(xs), min(ys), max(xs) + 1 - min(xs), max(ys) + 1 - min(ys)]

    def near(a, b, tolerance: float) -> bool:
        return (isinstance(a, list) and len(a) == len(b)
                and all(isinstance(v, (int, float)) and abs(v - w) <= tolerance for v, w in zip(a, b)))

    def occlusion(entry: dict, state: str, blockers: list) -> bool:
        blocked = entry.get("blocked")
        counts = {"clear": blocked == 0, "blocked": blocked == 9}.get(state, isinstance(blocked, int) and 0 < blocked < 9)
        return entry.get("occlusion") == state and counts and entry.get("blockers") == blockers

    def picked(shot: dict, index: int, node: str, z: float) -> bool:
        """A hit names the box whose color the screenshot shows there, on the face nearest the camera."""
        pick = shot["picks"][index]
        return (pick.get("status") == "hit" and pick.get("node") == node and shown(shot["image"], points[index]) == node
                and near(pick.get("position"), list(world(points[index], z)), 0.05))

    def empty(shot: dict) -> bool:
        miss, outside = shot["picks"][2], shot["picks"][3]
        return (miss.get("status") == "miss" and outside.get("status") == "outside" and shown(shot["image"], points[2]) == ""
                and not any(key in pick for pick in (miss, outside) for key in ("node", "position")))

    def other_clear(shot: dict) -> bool:
        return occlusion(shot["other"], "clear", []) and picked(shot, 1, "Other", 0.5)

    clear = look()
    addons_require(len(clear["red"]) > 1500, "view_3d target did not render red")
    full = clear["target"].get("bounds")
    # The reported rectangle is the red silhouette; a flipped axis or wrong aspect misses by far more.
    addons_require(near(full, red_bounds(clear["red"]), 2), "view_3d bounds differ from the red pixel bounds")
    addons_require(near(full, [screen(0.7, 1.1, -0.5)[0], screen(0.7, 1.1, 0.5)[1],
                               screen(1.7, 1.1, 0.5)[0] - screen(0.7, 1.1, -0.5)[0],
                               screen(0.7, 0.1, -0.5)[1] - screen(0.7, 1.1, 0.5)[1]], 2),
                   "view_3d bounds differ from the projected box corners")
    addons_require(occlusion(clear["target"], "clear", []), "a hidden mesh occluded the view_3d target")
    addons_require(picked(clear, 0, "Target", 0.5) and other_clear(clear) and empty(clear),
                   "view_3d picks differ from the unoccluded screenshot")

    show = addons_call(client, "node_set_property", {"scene": scene, "node": "Blocker", "property": "visible", "value": True})
    hidden = look()
    addons_require(not hidden["red"], "covering blocker left red pixels")
    addons_require(near(hidden["target"].get("bounds"), full, 0.01), "occlusion changed the view_3d geometric bounds")
    addons_require(occlusion(hidden["target"], "blocked", ["Blocker"]), "covered view_3d target was not reported blocked")
    addons_require(picked(hidden, 0, "Blocker", 2.1) and other_clear(hidden) and empty(hidden),
                   "view_3d picks differ from the fully occluded screenshot")

    addons_call(client, "node_set_property", {"scene": scene, "node": "Blocker", "property": "position",
                                             "value": typed("Vector3", *beside)})
    partly = look()
    share = len(partly["red"]) / len(clear["red"])
    addons_require(0.15 < share < 0.6, "moved blocker did not leave part of the red target visible")
    left = red_bounds(partly["red"])
    # The blocker now starts about three tenths across the target, so only its left part stays red.
    addons_require(abs(left[0] - full[0]) <= 2 and left[0] + left[2] < full[0] + full[2] * 0.5,
                   "moved blocker did not cover the right side of the target")
    addons_require(near(partly["target"].get("bounds"), full, 0.01), "partial occlusion changed the view_3d geometric bounds")
    addons_require(occlusion(partly["target"], "partial", ["Blocker"]), "partly covered view_3d target was not reported partial")
    # The target's center lies under the blocker, so the same point still picks the blocker.
    addons_require(picked(partly, 0, "Blocker", 2.1) and other_clear(partly) and empty(partly),
                   "view_3d picks differ from the partly occluded screenshot")

    restored = addons_call(client, "transaction_revert", {"id": show["transaction"]["id"], "cascade": True})
    addons_require(restored["reverted"] == 2, "blocker move was not reverted")
    again = look()
    addons_require(len(again["red"]) == len(clear["red"]) and red_bounds(again["red"]) == red_bounds(clear["red"]),
                   "hiding the blocker did not restore the red pixels")
    addons_require(near(again["target"].get("bounds"), full, 0.01) and occlusion(again["target"], "clear", []),
                   "hiding the blocker did not restore a clear view_3d target")
    addons_require(picked(again, 0, "Target", 0.5) and other_clear(again) and empty(again),
                   "view_3d picks did not recover after hiding the blocker")

    # Framing against pixels. A visible box covers the share of the frame its red pixels span.
    def fraction(entry: dict, want: float, tolerance: float) -> bool:
        got = entry.get("bounds_fraction")
        return type(got) in (int, float) and 0 <= got <= 1 and abs(got - want) <= tolerance

    spans = red_bounds(clear["red"])
    framed = look(True)
    addons_require(framed["target"].get("framing") == "visible" and framed["other"].get("framing") == "visible"
                   and near(framed["target"].get("bounds"), full, 0.01) and occlusion(framed["target"], "clear", [])
                   and fraction(framed["target"], spans[2] * spans[3] / (640 * 360), 0.002)
                   and len(framed["red"]) == len(clear["red"]), "visible target framing differs from its red pixels")
    cover = addons_call(client, "node_set_property", {"scene": scene, "node": "Blocker", "property": "visible", "value": True})
    covered = look(True)
    addons_require(not covered["red"] and covered["target"].get("framing") == "blocked"
                   and occlusion(covered["target"], "blocked", ["Blocker"])
                   and fraction(covered["target"], framed["target"]["bounds_fraction"], 1e-6)
                   and covered["other"].get("framing") == "visible", "covered target framing differs from the screenshot")
    addons_require(addons_call(client, "transaction_revert", {"id": cover["transaction"]["id"], "cascade": True})["reverted"] == 1,
                   "framing blocker was not reverted")
    # Control: the camera inside the Target, its left face 0.06 from the view axis and cut by the
    # near plane. Back faces are culled, so no red is drawn, yet the far faces still answer every
    # occlusion ray. Occlusion alone reads clear over nearly the whole frame; framing must not.
    enter = addons_call(client, "node_set_property", {"scene": scene, "node": "Camera", "property": "position",
                                                      "value": typed("Vector3", 0.76, 0.6, 0.3)})
    run = gpu_run(client, {"scene": scene, "duration": 0.4, "screenshots": {"at": [0.3]},
                           "view_3d": {"at": [0.3], "nodes": ["Target", "Other"], "clearance": True}})
    rows, images = gpu_captures(run, workspace, root)
    views = run.get("views_3d")
    addons_require(len(images) == 1 and isinstance(views, list) and len(views) == 1 and views[0].get("status") == "ok"
                   and views[0].get("frame") == rows[0]["frame"], "entered camera view_3d or capture differs")
    inside, apart = views[0].get("objects", [{}, {}])[:2]
    addons_require(not any(leads(rah_gpu.pixel(images[0], x, y), 0) for y in range(360) for x in range(640)),
                   "camera inside the target still rendered red")
    cut_left = 320 - 0.06 / 0.05 * focal
    addons_require(inside.get("status") == "in_view" and occlusion(inside, "clear", []) and inside.get("samples") == 9
                   and near(inside.get("bounds"), [cut_left, 0, 640 - cut_left, 360], 2),
                   "camera inside the target no longer reports clear occlusion over the cut bounds " + repr(inside))
    addons_require(inside.get("near_clipped") is True and inside.get("camera_inside_bounds") is True
                   and views[0].get("camera_clip_risks") == ["Target"]
                   and views[0].get("clearance", {}).get("nodes") == ["Target"], "entered camera clip checks differ")
    addons_require(inside.get("framing") == "near_cut" and fraction(inside, (640 - cut_left) / 640, 0.004)
                   and inside["bounds_fraction"] > 0.9, "camera inside the target was not framed as near_cut")
    addons_require(apart.get("status") == "outside" and not ({"bounds_fraction", "framing"} & apart.keys()),
                   "out of view mesh reports framing")
    addons_require(addons_call(client, "transaction_revert", {"id": enter["transaction"]["id"], "cascade": True})["reverted"] == 1,
                   "camera move was not reverted")
    back = look(True)
    addons_require(len(back["red"]) == len(clear["red"]) and back["target"].get("framing") == "visible"
                   and fraction(back["target"], framed["target"]["bounds_fraction"], 1e-6)
                   and occlusion(back["target"], "clear", []) and other_clear(back),
                   "target framing did not recover after the camera left it")

    # Flip sides every idle frame. A sample taken before _process would
    # agree with the previous image instead of this frame's pixels.
    addons_call(client, "script_write", {"path": "res://flip.gd", "source": """extends MeshInstance3D

func _process(_delta: float) -> void:
    position.x = -position.x
"""})
    addons_call(client, "scene_build", {"path": "res://flip.tscn", "nodes": [
        {"name": "World", "type": "Node3D"},
        dict(box("Target", "res://view_box.tres", target), script="res://flip.gd"),
        {"name": "Camera", "type": "Camera3D", "properties": {"position": typed("Vector3", 0, 0, eye)}}]})
    flip = gpu_run(client, {"scene": "res://flip.tscn", "duration": 0.4, "screenshots": {"at": [0.3, 0.4]},
                            "view_3d": {"at": [0.3, 0.4], "points": [on_target, [640 - on_target[0], on_target[1]]]}})
    shots, images = gpu_captures(flip, workspace, root)
    addons_require(len(shots) == len(flip["views_3d"]) == 2, "missing moving mesh sample")
    for row, shot, image in zip(flip["views_3d"], shots, images):
        hits = [p["point"] for p in row["picks"] if p.get("node") == "Target"]
        addons_require(row["frame"] == shot["frame"] and len(hits) == 1 and shown(image, list(map(round, hits[0]))) == "Target",
                       "view_3d pick disagrees with mesh moved in idle processing")


def gpu_player_captures(client: MCPClient, workspace: Path, root: Path) -> None:
    """Check name routing, frame pixels and independent collection after group cleanup."""
    names = ["guest", "idle", "host", "other"]
    args = {"scene": "res://frames.tscn", "instances": names, "duration": 0.5, "fps": 30,
            "network": {"host": "host", "timeout": 20}, "screenshots": {"at": [0.5, 0.1]},
            "plans": [{"instance": "idle", "screenshots": {"at": []}},
                      {"instance": "guest", "screenshots": {"at": [0.4, 0.2, 0.3]}}]}
    group = addons_call(client, "game_run", args)
    players = group["instances"]
    addons_require(group["network"]["status"] == "ready" and [p["instance"] for p in players] == names,
                   "GPU network or player order differs")
    addons_require(len({p["pid"] for p in players}) == len({p["run_id"] for p in players}) == len(names),
                   "GPU player identities overlap")
    for player, expected in zip(players, ([12, 18, 24], [], [6, 30], [6, 30])):
        member = player["instance"]
        addons_require(player["ended_by"] == "duration" and player["exit_code"] == 0,
                       f"GPU player {member} exited unexpectedly at frame {player['frames']}")
        addons_require(not player["focus"], f"GPU player {member} took focus")
        addons_require(not player["errors"] and not player["warnings"],
                       f"GPU player {member} reported {len(player['errors'])} errors and {len(player['warnings'])} warnings")
        rows, images = gpu_captures(player, workspace, root)
        addons_require([row["frame"] for row in rows] == expected and not gpu_frame_problems(rows, images),
                       "per-player capture timing or pixels differ")
        folder = workspace.parent / "state" / "runs" / f"{player['run_id']}-{player['pid']}"
        addons_require(all(Path(row["path"]).parent == folder for row in rows) and folder.exists() == bool(rows),
                       "per-player capture folder differs")
        if rows:
            proof = addons_call(client, "artifact_collect", {"artifact_id": player["run_id"], "name": player["instance"]})
            addons_require(proof["files"] == {Path(row["path"]).name: row["sha256"] for row in rows},
                           "per-player artifact differs")
    isolated = addons_call(client, "game_run", {"scene": "res://instances.tscn", "duration": 0.5,
                                                 "instances": ["guest", "host"], "screenshots": {"at": [0.25]},
                                                 "probes": [{"path": ".:isolated"}, {"path": ".:label"}]})
    addons_require(len(isolated["instances"]) == 2 and all(
        p["exit_code"] == 0 and not p["errors"] and not p["warnings"] and len(p["screenshots"]) == 1
        and p["probes"][-1]["values"] == {".:isolated": True, ".:label": p["instance"]}
        for p in isolated["instances"]), "capturing players did not retain isolated storage")
    shots = [Path(p["screenshots"][0]["path"]) for p in isolated["instances"]]
    addons_require(shots[0].parent != shots[1].parent, "capturing players shared a screenshot folder")
    addons_require(not any(workspace.parent.glob("state/players-*/game-*")), "GPU player files retained")
    addons_call(client, "game_run", dict(args, plans=[{"instance": "guest", "screenshots": {"at": [1]}}]),
                error="bad_argument", mentions="guest")


def check_collected_frames(client: MCPClient, result: dict, data: Path) -> None:
    from .protocol import protocol_snapshot

    args = dict(artifact_id=result["run_id"], name="frames")
    expected = {Path(row["path"]).name: row["sha256"] for row in result["screenshots"]}
    receipt = addons_call(client, "artifact_collect", args)
    output = data / "deliveries/frames"
    addons_require(Path(receipt["path"]) == output and receipt["files"] == expected == protocol_snapshot(output),
                   "collected screenshots or destination differ")
    addons_call(client, "artifact_collect", args, error="conflict")
    Path(result["screenshots"][0]["path"]).write_bytes(b"changed after capture")
    addons_call(client, "artifact_collect", dict(args, name="tainted"), error="conflict")
    addons_require(not (output.parent / "tainted").exists() and protocol_snapshot(output) == expected,
                   "changed screenshots published or successful delivery overwritten")


def gpu_visual_checks(client: MCPClient, original: dict, repeat: dict) -> None:
    """Reuse a pinned delivery, check verified diffs, and never approve a replacement implicitly."""
    import json
    import rah_gpu
    from .protocol import protocol_snapshot

    def collect(run, name, **kwargs):
        return addons_call(client, "artifact_collect", dict(artifact_id=run["run_id"], name=name, **kwargs))

    baseline = collect(original, "approved")
    folder = Path(baseline["path"])
    options = {"baseline": "approved", "sha256": baseline["screenshots_sha256"]}
    same = collect(repeat, "repeat", compare=options)
    frame = "frame-30-0.png"
    addons_require(same["comparison"]["passed"] and same["comparison"]["frames"][frame]["status"] == "identical",
                   "repeat frame differed")
    changed = gpu_run(client, {"scene": "res://frames.tscn", "duration": 1, "screenshots": {"at": [0.5, 0.8]}})
    receipt = collect(changed, "changed", compare=options)
    report = receipt["comparison"]
    row = report["frames"][frame]
    output = Path(receipt["path"])
    addons_require(not report["passed"] and row["status"] == "changed" and row["changed_pixels"] > 0
                   and report["frames"]["frame-48-1.png"]["status"] == "unexpected",
                   "changed or unexpected frame passed")
    addons_require(json.loads((output / "comparison.json").read_text(encoding="utf-8")) == report
                   and protocol_snapshot(output) == receipt["files"], "published comparison differs")
    mask = rah_gpu.decode_png(output / row["diff"])
    addons_require(rah_gpu.pixel(mask, 630, 350)[:3] == (255, 0, 255), "changed pixel missing from diff")
    reverse = collect(repeat, "reverse", compare={"baseline": "changed", "sha256": receipt["screenshots_sha256"],
                                                "max_changed_pixels": row["changed_pixels"]})["comparison"]
    addons_require(not reverse["passed"] and reverse["frames"][frame]["status"] == "tolerated"
                   and reverse["frames"]["frame-48-1.png"]["status"] == "missing", "missing frame passed")
    addons_require(collect(changed, "again")["files"] == {name: sha for name, sha in receipt["files"].items()
                                                          if name.startswith("frame-")}, "comparison mutated the run")
    # Compare a single changed frame at the exact tolerance boundary and one level below.
    single = gpu_run(client, {"scene": "res://frames.tscn", "duration": 1, "screenshots": {"at": [0.5]}})
    delta = row["max_delta"]
    accepted = collect(single, "allowed", compare=dict(options, tolerance=delta))["comparison"]
    rejected = collect(single, "strict", compare=dict(options, tolerance=delta - 1))["comparison"]
    addons_require(delta > 0 and accepted["frames"][frame]["max_delta"] == delta, "single changed frame differs")
    addons_require(accepted["passed"] and accepted["frames"][frame]["status"] == "tolerated"
                   and accepted["frames"][frame]["changed_pixels"] == 0 and not rejected["passed"]
                   and rejected["frames"][frame]["changed_pixels"] > 0, "pixel tolerance boundary differs")
    width = addons_call(client, "settings_set", {"key": "display/window/size/viewport_width", "value": 512})
    try:
        narrow = gpu_run(client, {"duration": 1, "screenshots": {"at": [0.5]}})
        resized = collect(narrow, "resized", compare=dict(options, tolerance=255))["comparison"]
        mismatch = resized["frames"][frame]
        addons_require(not resized["passed"] and mismatch["status"] == "size_mismatch"
                       and mismatch["baseline_size"] == [640, 360] and mismatch["size"] == [512, 360],
                       "pixel tolerance concealed a viewport resize")
    finally:
        addons_call(client, "transaction_revert", {"id": width["transaction"]["id"]})
    args = {"artifact_id": repeat["run_id"], "name": "refused"}
    for updates, code in [({"baseline": "../escape"}, "bad_argument"), ({"baseline": "absent"}, "not_found"),
                          ({"tolerance": 256}, "bad_argument"), ({"max_changed_pixels": -1}, "bad_argument"),
                          ({"sha256": "0" * 64}, "conflict")]:
        addons_call(client, "artifact_collect", dict(args, compare=dict(options, **updates)), error=code)
    addons_require(protocol_snapshot(folder) == baseline["files"], "baseline was overwritten")
    (folder / frame).write_bytes(b"changed after approval")
    addons_call(client, "artifact_collect", dict(args, compare=options), error="conflict")
    addons_require(not (folder.parent / "refused").exists(), "failed comparison published a delivery")


def gpu_addon_fixture(tmp: Path, name: str) -> Path:
    fixture = tmp / name
    shutil.copytree(REPO / "tests" / "fixtures" / "addon_api", fixture)
    plugin = fixture / "addons" / "rah_demo" / "plugin.gd"
    script = plugin.read_text(encoding="utf-8")
    original = '_register(registry, "rah_demo_echo", "Echo a message.", _echo, true, {"message": {"type": "string"}}, ["message"])'
    replacement = original[:-1] + ', false, ["gpu"])'
    addons_require(script.count(original) == 1, "GPU addon fixture differs")
    plugin.write_text(script.replace(original, replacement), encoding="utf-8")
    return fixture


def gpu_switch_block_and_crash(cfg: rah_build.Config, tmp: Path, observer) -> None:
    """Jobs block a mode switch; a crash during a pending switch fails the call and recovers."""
    fixture = gpu_addon_fixture(tmp, "gpu-addon-fixture")
    client = start_client(cfg, fixture, tmp / "gpu-addon", "gpu-addon", env_overlay={"RAH_ADDON_CLEAN_CHECK": "1"}, allow_mode_switch=True)
    try:
        observer.set_root(client.proc.pid, client.job.handle)
        initialize(client)
        addons_call(client, "addons_enable", {"addons": ["rah_demo"]}, changed=True)
        job = addons_call(client, "rah_demo_slow", {"suspend": True})["job"]
        blocked = addons_call(client, "rah_demo_echo", {"message": "blocked"}, error="mode_switch_blocked", mentions=job)
        addons_require(blocked.get("_meta", {}).get("rah/mode_required") is None, "blocked switch still advertised a mode switch")
        addons_require(addons_call(client, "host_info").get("mode") == "data", "blocked call switched modes")
        addons_require(addons_call(client, "job_status", {"job": job}).get("state") == "running", "blocked switch aborted the job")
        addons_call(client, "job_cancel", {"job": job, "force": True})
        state = addons_call(client, "job_status", {"job": job}).get("state")
        addons_require(state in {"failed", "cancelled"}, "forced cancel left the job running")
        addons_call(client, "rah_demo_echo", {"message": "uncollected"}, error="mode_switch_blocked", mentions=job)
        addons_require(addons_call(client, "host_info").get("mode") == "data", "uncollected result switched modes")
        addons_request(client, "tools/call", {"name": "job_result", "arguments": {"job": job}})
        reply = addons_call(client, "rah_demo_echo", {"message": "switch"})
        addons_require(reply.get("message") == "switch", "GPU addon call did not survive mode switch")
        addons_require(addons_call(client, "host_info").get("mode") == "gpu", "GPU addon did not switch modes")
        groups = addons_call(client, "addons_list")["value"]
        addons_require(any(group.get("id") == "rah_demo" and group.get("enabled") for group in groups), "mode switch lost enabled addon")
        observer.forget_job(client.job.handle)
        addons_require(client.close() == 0, "switch sandbox shutdown failed")
        client = None
        # Crash inside the switch window: the launcher holds the pending switch for 6 s.
        client = start_client(cfg, fixture, tmp / "gpu-crash", "gpu-crash", allow_mode_switch=True, test_tools=True,
                              env_overlay={"RAH_ADDON_CLEAN_CHECK": "1", "RAH_TEST_SWITCH_HOLD_MS": "6000"})
        observer.set_root(client.proc.pid, client.job.handle)
        initialize(client)
        addons_call(client, "addons_enable", {"addons": ["rah_demo"]}, changed=True)
        first = addons_call(client, "host_info")
        addons_require(first.get("mode") == "data", "crash session did not start in data mode")
        pending = client.send("tools/call", {"name": "rah_demo_echo", "arguments": {"message": "pending"}})
        time.sleep(1.0)
        started = time.monotonic()
        gpu_kill(first["pid"])
        failed = client.wait_for(lambda m: m.get("id") == pending, 120)
        addons_require(isinstance(failed, dict) and "error" in failed and failed["error"].get("code") == -32603
                       and "sandbox stopped" in failed["error"].get("message", ""), "pending switch call was not failed by the crash")
        addons_require(time.monotonic() - started < 4.5, "pending switch call waited for the held switch")
        note = client.wait_for(lambda m: m.get("method") == "notifications/message", 300)
        addons_require(note is not None, "crash during a pending switch sent no restart notification")
        second = addons_call(client, "host_info")
        addons_require(second.get("mode") == "data" and second.get("pid") != first.get("pid"), "recovery did not restart in data mode")
        # The add-on history was cleared with the crash, so nothing stale is restored or replayed.
        addons_call(client, "rah_demo_echo", {"message": "stale"}, error="not_enabled")
        addons_call(client, "addons_enable", {"addons": ["rah_demo"]}, changed=True)
        again = addons_call(client, "rah_demo_echo", {"message": "recovered"})
        addons_require(again.get("message") == "recovered" and addons_call(client, "host_info").get("mode") == "gpu",
                       "session did not switch after crash recovery")
    finally:
        if client is not None:
            observer.forget_job(client.job.handle)
            addons_require(client.close() == 0, "crash sandbox shutdown failed")


def gate_gpu(cfg: rah_build.Config, tmp: Path) -> None:
    import rah_gpu

    fixture = REPO / "tests" / "fixtures" / "playtest"
    client = None
    observer = None
    problems = []
    report = None
    notes = []
    native_focus = None
    try:
        client = start_client(cfg, fixture, tmp / "gpu-data-mode", "gpu-data-refusal")
        initialize(client)
        addons_call(client, "game_run", {"duration": 1, "screenshots": {"at": [0.5]}}, error="mode_required", mentions="gpu")
        players = {"duration": 0.5, "instances": ["left", "right"],
                   "plans": [{"instance": "right", "screenshots": {"at": [0.25]}}]}
        addons_call(client, "game_run", players, error="mode_required", mentions="gpu")
        addons_require(client.close() == 0, "data sandbox shutdown failed")
        client = None
        observer = rah_gpu.WindowObserver()
        problems.extend(rah_gpu.negative_selftests(observer, gpu_launch))
        client = start_client(cfg, fixture, tmp / "gpu-mode", "gpu-render", mode="gpu")
        observer.set_root(client.proc.pid, client.job.handle)
        initialize(client)
        info = addons_call(client, "host_info")
        addons_require(info.get("mode") == "gpu", "host mode differs")
        workspace = Path(info["project"]["path"]).resolve()
        state = workspace.parent / "state"
        shots = tmp / "gpu-mode"
        sandbox_line = gpu_command_line(info["pid"])
        addons_require("--rah-background" in sandbox_line and "--single-window" in sandbox_line,
                       "GPU sandbox editor was not started with --rah-background and --single-window")
        gpu_player_captures(client, workspace, shots)
        gpu_shader_write(client, workspace, shots)
        gpu_textured_model(client, workspace, shots)
        gpu_skinned_slide(client, workspace, shots)
        gpu_look_at_3d(client, workspace, shots)
        gpu_view_3d(client, workspace, shots)
        addons_require(pointer_matches(gpu_run(client, pointer_plan())), "GPU pointer or control responses differ")
        initial = addons_call(client, "game_run", {
            "interactive": "start", "audio": {}, "scene": "res://frames.tscn", "probes": [{"path": ".:frames"}]})
        for frame in (6, 12):
            timeline = [{"t": 0, "call": "playtest_tone", "args": {}}] if frame == 6 else []
            session = addons_call(client, "game_run", {"interactive": "step", "run_id": initial["run_id"],
                                                       "frames": 6, "capture": True, "timeline": timeline})
            addons_require(session["state"] == "paused" and session["values"][".:frames"] == frame
                           and session["pid"] == initial["pid"], "interactive GPU step differs")
        rows, images = gpu_captures(session, workspace, shots)
        addons_require([row["frame"] for row in rows] == [6, 12] and not gpu_frame_problems(rows, images),
                       "interactive capture frame differs")
        addons_require(addons_call(client, "game_stop")["stopped"], "interactive GPU stop failed")
        proof = addons_call(client, "artifact_collect", {"artifact_id": initial["run_id"], "name": "stepped"})
        final = addons_call(client, "game_run", {"interactive": "inspect", "run_id": initial["run_id"]})
        audio = final["audio"]
        addons_require(not audio["silent"] and audio["sample_frames"] * 5 == audio["sample_rate"],
                       "interactive audio did not follow physics time")
        expected = {Path(row["path"]).name: row["sha256"] for row in rows}
        expected["audio.wav"] = audio["sha256"]
        addons_require(proof["files"] == expected, "interactive capture collection differs")
        mouse = gpu_run(client, mouse_plan())
        addons_require(mouse["probes"][-1]["values"][".:samples"] == MOUSE_SAMPLES,
                       "GPU mouse coordinates differ")
        # The original scene: PNG integrity, size, content present, identical repeats.
        captures = []
        originals = []
        for _ in range(2):
            result = gpu_run(client, {"duration": 1, "fps": 60, "screenshots": {"at": [0.5]}})
            rows, images = gpu_captures(result, workspace, shots)
            addons_require(len(rows) == 1, "screenshot count differs")
            image = rah_gpu.inspect_png(Path(rows[0]["path"]))
            addons_require(image["nonblank"] and (image["width"], image["height"]) == (640, 360), "screenshot is blank or viewport size differs")
            addons_require(images[0]["sha256"] == image["sha256"], "screenshot hash differs")
            captures.append(image["sha256"])
            originals.append(result)
        gpu_visual_checks(client, *originals)
        addons_require(captures[0] == captures[1], "fixed-fps screenshots differ")
        # Positive control for the taskbar check (patch 0028): the hidden sandbox window is
        # visible off the desktop, so it must be found, and with no taskbar button. Game windows
        # are covered by the observer, which flags any family window that has one.
        family_windows, taskbar_windows = observer.family_taskbar_check()
        addons_require(family_windows >= 1, "taskbar check found no visible sandbox window")
        addons_require(taskbar_windows == 0, "a GPU sandbox window has a taskbar button")
        # Frame-dependent content: each capture shows the pixels of its own physics frame.
        runs = []
        for _ in range(2):
            result = gpu_run(client, {"scene": "res://frames.tscn", "duration": 1, "fps": 60,
                                      "screenshots": {"at": [0.8, 0.1, 0.5, 0.3]}})
            rows, images = gpu_captures(result, workspace, shots)
            addons_require([row.get("frame") for row in rows] == [6, 18, 30, 48], "frame fixture capture timing differs")
            bad = gpu_frame_problems(rows, images)
            addons_require(not bad, "; ".join(bad))
            runs.append([image["sha256"] for image in images])
        addons_require(runs[0] == runs[1], "frame fixture captures differ between runs")
        slower = gpu_run(client, {"scene": "res://frames.tscn", "duration": 1, "fps": 30,
                                  "screenshots": {"at": [0.5, 0.1, 0.4, 0.2, 0.3]}})
        rows, images = gpu_captures(slower, workspace, shots)
        addons_require([row.get("frame") for row in rows] == [6, 12, 18, 24, 30], "multi-capture timing differs")
        addons_require(slower.get("ended_by") == "duration", "multi-capture run did not finish")
        bad = gpu_frame_problems(rows, images)
        addons_require(not bad, "; ".join(bad))
        check_collected_frames(client, slower, shots)
        # At 30 FPS the engine can schedule another physics tick before drawing.
        addons_call(client, "resource_create", {"path": "res://ball.tres", "class": "SphereShape3D"})
        addons_call(client, "scene_build", {"path": "res://fall.tscn", "nodes": [
            {"name": "World", "type": "Node3D"}, {"name": "Ball", "type": "RigidBody3D"},
            {"name": "Shape", "type": "CollisionShape3D", "parent": "Ball",
             "properties": {"shape": {"resource": "res://ball.tres"}}}]})
        for scene, path in [("main", "Player/Falling:position:y"), ("fall", "Ball:position:y")]:
            fall = {"scene": f"res://{scene}.tscn", "duration": 1, "fps": 30,
                    "probes": [{"path": path, "at": [0.25, 0.5, 0.75]}]}
            free = gpu_run(client, fall)
            capture = dict(fall, screenshots={"at": [0.1, 0.2, 0.3, 0.4, 0.5]})
            if scene == "fall":
                capture["motion_3d"] = {"at": [0.25, 0.5, 0.75, 1], "nodes": ["Ball"], "stuck_distance": 0}
                capture["physics_3d"] = {"at": [0.25, 0.5, 0.75, 1], "nodes": ["Ball"],
                                         "rays": [{"from": [0, 2, 0], "to": [0, -10, 0]}]}
            held = gpu_run(client, capture)
            if scene == "fall":
                samples = held["physics_3d"]
                motion = held["motion_3d"]
                addons_require([row["frame"] for row in motion] == [15, 30, 45, 60]
                               and all(row["objects"][0]["position"] == physics["objects"][0]["position"]
                                       for row, physics in zip(motion, samples))
                               and all(row["objects"][0]["stuck"] is False for row in motion[1:]),
                               "movement and physics disagree during screenshot capture")
                addons_require([row["frame"] for row in samples] == [15, 30, 45, 60]
                               and all(row["rays"][0].get("collider") == "Ball"
                                       and row["objects"][0]["position"][1] == probe["values"][path]
                                       for row, probe in zip(samples, free["probes"])),
                               "physics inspection with captures differs from the uncaptured fall")
            y = free["probes"][-1]["values"][path]
            addons_require(len(free["probes"]) == 4 and free["probes"] == held["probes"]
                           and len(held["screenshots"]) == 5 and (y > 300 if scene == "main" else y < -3),
                           f"a screenshot changed falling-body simulation in {scene}")
        # Embedded dialog, popup menu and secondary Window: nothing native, nothing focused.
        embedded = gpu_run(client, {"scene": "res://subwindows.tscn", "duration": 0.5, "screenshots": {"at": [0.4]}})
        log = "\n".join(embedded.get("log", []))
        addons_require("RAH_FIXTURE_EMBEDDING true" in log, "game did not embed its subwindows despite --single-window")
        addons_require(len(embedded.get("screenshots", [])) == 1, "embedded subwindow run did not capture")
        # A force_native Window cannot be embedded: it is reported, and the observer sees it.
        observer.set_case("native")
        native = gpu_run(client, {"scene": "res://subwindows_native.tscn", "duration": 0.5}, quiet=False)
        time.sleep(0.3)
        observer.set_case("")
        shown = [w for w in native.get("warnings", []) if w.get("code") == "native_window_shown"]
        addons_require(len(shown) == 1 and shown[0].get("path", "").endswith("/NativeWindow"), "native window was not reported")
        addons_require(native.get("exit_code") == 0 and native.get("errors") == [] and len(native.get("warnings", [])) == 1,
                       "native window run exit or diagnostics differ")
        native_focus = native.get("focus")
        # Screenshot output containment: a redirected runs folder must receive nothing.
        runs_dir = state / "runs"
        addons_require(runs_dir.is_dir(), "screenshot run folder missing")
        redirect = tmp / "gpu-redirect"
        redirect.mkdir()
        moved = state / "runs-real"
        runs_dir.rename(moved)
        gpu_make_junction(runs_dir, redirect)
        try:
            refused = addons_call(client, "game_run", {"duration": 1, "screenshots": {"at": [0.5]}}, error="bad_argument", mentions="screenshot")
            addons_require(refused.get("isError") is True, "redirected screenshot folder was accepted")
            addons_call(client, "game_run", {"duration": 1, "audio": {}}, error="bad_argument", mentions="audio")
            addons_require(not any(redirect.iterdir()), "capture was written through a redirected folder")
        finally:
            gpu_remove_junction(runs_dir)
            if moved.exists() and not runs_dir.exists():
                moved.rename(runs_dir)
        gpu_run(client, {"duration": 1, "screenshots": {"at": [0.5]}})
        observer.forget_job(client.job.handle)
        addons_require(client.close() == 0, "GPU sandbox shutdown failed")
        client = None
        client = start_client(cfg, fixture, tmp / "gpu-switch", "gpu-switch", allow_mode_switch=True)
        observer.set_root(client.proc.pid, client.job.handle)
        initialize(client)
        before = addons_call(client, "host_info")
        addons_require(before.get("mode") == "data", "switch session did not start in data mode")
        change = addons_call(client, "node_add", {"scene": "res://main.tscn", "type": "Node", "name": "SwitchMarker"})
        transaction = change["transaction"]["id"]
        result = addons_call(client, "game_run", players)
        addons_require([[s["frame"] for s in p["screenshots"]] for p in result["instances"]] == [[], [15]],
                       "switched offline group captured the wrong player")
        after = addons_call(client, "host_info")
        addons_require(after.get("mode") == "gpu" and after["project"]["path"] == before["project"]["path"], "mode switch changed workspace")
        rows = addons_call(client, "transaction_list", {"limit": 1000})["transactions"]
        addons_require(any(row.get("id") == transaction for row in rows), "mode switch lost transaction")
        observer.forget_job(client.job.handle)
        addons_require(client.close() == 0, "switch sandbox shutdown failed")
        client = None
        gpu_switch_block_and_crash(cfg, tmp, observer)
    except Exception as error:
        problems.append(str(error) if isinstance(error, (AddonsFailure, RuntimeError, ValueError)) else "GPU gate operation failed")
    finally:
        if client is not None:
            try:
                if observer is not None:
                    observer.forget_job(client.job.handle)
                if client.close() != 0:
                    problems.append("GPU sandbox shutdown failed")
            except Exception:
                problems.append("GPU sandbox cleanup failed")
        if observer is not None:
            try:
                report = observer.close()
            except Exception:
                problems.append("window observation failed")
    if report is not None:
        problems.extend(rah_gpu.expect_selftests(report))
        scoped = ("native", "selftest-window", "selftest-foreground", "selftest-orphan", "selftest-control")
        problems.extend(report.problems(expected=scoped))
        if not report.violations.get("native"):
            problems.append("observer did not see the force_native window")
        elif "foreground window" in report.violations["native"] and native_focus is not True:
            problems.append("a native game window took the foreground but focus was not reported")
        notes.append(f"{report.processes} processes, {len(report.gaps)} unattributed observations")
    record("gpu", not problems, "; ".join(problems) if problems else
           "hidden windows and focus (negative self-tests, embedded subwindows, reported native window), no taskbar buttons, frame-exact single and per-player screenshots, visual tolerances and dimensions, 2D and 3D capture physics, "
           "shader replacement and revert, textured GLB import, skinned mesh playback, 3D look-at aim with material, light and environment edits and reverts, 3D view bounds, mesh occlusion and picks against pixels, redirected output refused, jobs block switches, crash during a pending switch recovered, data-mode refusal verified; "
           + ", ".join(notes))
