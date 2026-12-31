import re
import struct
import sys
import zlib
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import rah_gates as gates  # noqa: E402
import rah_gpu  # noqa: E402

MONITORS = [(0, 0, 100, 100), (-100, 0, 0, 100)]


def chunk(kind, payload):
    return struct.pack(">I", len(payload)) + kind + payload + struct.pack(">I", zlib.crc32(kind + payload))


def png(pixels, width=2, height=1, color=6):
    header = struct.pack(">IIBBBBB", width, height, 8, color, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(pixels)) + chunk(b"IEND", b"")


def record(case="", pid=None, ctime=None, tid=7, member=False, foreground=False, visible=True, rect=(200, 0, 220, 20)):
    return rah_gpu.Record(case, "poll", 0, 1, tid, pid, ctime, member, foreground, visible, rect, 0.0)


def test_process_tree_helper():
    assert rah_gpu.descendants(10, {11: 10, 12: 11, 13: 99}) == {10, 11, 12}


def test_evaluate_flags_family_windows_only():
    family = {(12, 5)}
    found, gaps = rah_gpu.evaluate([
        record(pid=12, ctime=5, rect=(100, 0, 120, 20)),         # family, off every monitor
        record(pid=13, ctime=5, foreground=True, rect=(0, 0, 10, 10)),   # not family
    ], family, {}, MONITORS)
    assert found == {} and gaps == []
    found, gaps = rah_gpu.evaluate([
        record(case="a", pid=12, ctime=5, foreground=True, visible=False),
        record(case="b", pid=12, ctime=5, rect=(-1, 0, 1, 1)),
    ], family, {}, MONITORS)
    assert found == {"a": ["foreground window"], "b": ["visible window intersects monitor"]}


def test_taskbar_eligibility_rule():
    child, tool, app = rah_gpu.WS_CHILD, rah_gpu.WS_EX_TOOLWINDOW, rah_gpu.WS_EX_APPWINDOW
    assert rah_gpu.taskbar_eligible(0, 0, owned=False)              # unowned plain window
    assert not rah_gpu.taskbar_eligible(0, 0, owned=True)           # owned window
    assert not rah_gpu.taskbar_eligible(0, tool, owned=False)       # tool window (patch 0028)
    assert rah_gpu.taskbar_eligible(0, app, owned=True)             # app window, even when owned
    assert rah_gpu.taskbar_eligible(0, app | tool, owned=False)     # app window wins over tool
    assert not rah_gpu.taskbar_eligible(child, app, owned=False)    # child windows never


def test_evaluate_flags_family_taskbar_windows_off_the_desktop():
    family = {(12, 5)}
    off = (5000, 0, 5640, 360)
    found, gaps = rah_gpu.evaluate([
        record(case="a", pid=12, ctime=5, rect=off)._replace(taskbar=True),
        record(case="b", pid=12, ctime=5, rect=off),                          # hidden, no button
        record(case="c", pid=13, ctime=5, rect=off)._replace(taskbar=True),   # not family
    ], family, {}, MONITORS)
    assert found == {"a": ["taskbar window"]} and gaps == []


def test_evaluate_uses_creation_time_not_bare_pid():
    # Same pid, different creation time: a reused pid is not the family process.
    found, gaps = rah_gpu.evaluate([record(pid=12, ctime=99, foreground=True)], {(12, 5)}, {}, MONITORS)
    assert found == {} and gaps == []


def test_evaluate_associates_late_and_keeps_unattributed():
    # Owner classified as non-member at event time, adopted into the family later.
    found, _ = rah_gpu.evaluate([record(pid=20, ctime=8, rect=(1, 1, 5, 5))], {(20, 8)}, {}, MONITORS)
    assert found == {"": ["visible window intersects monitor"]}
    # Window gone before its owner was read: attributed through a thread seen elsewhere.
    found, gaps = rah_gpu.evaluate([record(pid=None, tid=77, foreground=True)], {(20, 8)}, {77: (20, 8)}, MONITORS)
    assert found == {"": ["foreground window"]} and gaps == []
    # Never attributable: reported as a gap, not dropped and not a violation.
    found, gaps = rah_gpu.evaluate([record(pid=None, tid=78, foreground=True)], {(20, 8)}, {77: (20, 8)}, MONITORS)
    assert found == {} and len(gaps) == 1
    # Shown and destroyed before its geometry could be read, owner in the family: a gap.
    found, gaps = rah_gpu.evaluate([record(pid=20, ctime=8, visible=None, rect=None)], {(20, 8)}, {}, MONITORS)
    assert found == {} and len(gaps) == 1


def test_report_problems_respect_expected_cases():
    report = rah_gpu.ObserverReport({"native": ["foreground window"], "": ["visible window intersects monitor"]}, [], 3)
    assert report.problems(expected=("native",)) == ["visible window intersects monitor"]
    assert report.problems() == ["visible window intersects monitor", "native: foreground window"]


def test_png_nonblank_dimensions_and_integrity(tmp_path):
    path = tmp_path / "image.png"
    path.write_bytes(png(b"\0" + bytes([0, 0, 0, 255, 255, 0, 0, 255])))
    image = rah_gpu.inspect_png(path)
    assert (image["width"], image["height"], image["nonblank"]) == (2, 1, True)
    assert len(image["sha256"]) == 64
    path.write_bytes(png(b"\0" + bytes([0, 0, 0, 255] * 2)))
    assert rah_gpu.inspect_png(path)["nonblank"] is False
    corrupted = bytearray(path.read_bytes())
    corrupted[20] ^= 1
    path.write_bytes(corrupted)
    with pytest.raises(ValueError, match="checksum"):
        rah_gpu.inspect_png(path)


def test_png_pixels_and_filters(tmp_path):
    path = tmp_path / "pixels.png"
    # Two rows, RGB: a plain row, then a Sub-filtered row (each byte is a delta to its left pixel).
    top = b"\0" + bytes([10, 20, 30, 40, 50, 60])
    bottom = b"\1" + bytes([1, 2, 3, 1, 1, 1])
    path.write_bytes(png(top + bottom, width=2, height=2, color=2))
    image = rah_gpu.decode_png(path)
    assert rah_gpu.pixel(image, 1, 0) == (40, 50, 60)
    assert rah_gpu.pixel(image, 0, 1) == (1, 2, 3)
    assert rah_gpu.pixel(image, 1, 1) == (2, 3, 4)


def test_frame_fixture_formulas_match_the_gate():
    source = (ROOT / "tests" / "fixtures" / "playtest" / "scripts" / "frame_marker.gd").read_text(encoding="utf-8")
    color = re.search(r"Color8\(\(frame \* (\d+)\) % (\d+) \+ (\d+), \(frame \* (\d+)\) % (\d+) \+ (\d+), \(frame \* (\d+)\) % (\d+) \+ (\d+)\)", source)
    marker = re.search(r"return \(frame \* (\d+)\) % (\d+)", source)
    assert color and marker
    for frame in (1, 6, 18, 30, 48, 777):
        values = [int(v) for v in color.groups()]
        expected = tuple((frame * values[i]) % values[i + 1] + values[i + 2] for i in (0, 3, 6))
        assert gates.gpu_fixture_color(frame) == expected
        assert gates.gpu_fixture_marker_x(frame) == (frame * int(marker.group(1))) % int(marker.group(2))
    assert all(max(gates.gpu_fixture_color(f)) < 253 for f in range(1, 700))


def frame_image(frame, marker_frame=None, width=640, height=360):
    background = gates.gpu_fixture_color(frame)
    pixels = [list(background) for _ in range(width * height)]
    left = gates.gpu_fixture_marker_x(frame if marker_frame is None else marker_frame)
    for y in range(160, 184):
        for x in range(left, left + 24):
            pixels[y * width + x] = [255, 255, 255]
    rows = [bytes(v for p in pixels[y * width:(y + 1) * width] for v in p) for y in range(height)]
    return {"width": width, "height": height, "channels": 3, "rows": rows, "sha256": f"frame-{frame}-{marker_frame}"}


def test_frame_checks_accept_exact_frames_and_reject_stale_content():
    rows = [{"frame": 6}, {"frame": 18}, {"frame": 30}]
    good = [frame_image(row["frame"]) for row in rows]
    assert gates.gpu_frame_problems(rows, good) == []
    # Every capture is the first rendered image, labelled with the later frames.
    stale = [frame_image(6), frame_image(6), frame_image(6)]
    stale[1]["sha256"], stale[2]["sha256"] = "b", "c"
    assert gates.gpu_frame_problems(rows, stale)
    # Right background but the marker lags a frame behind.
    lagging = [frame_image(6), frame_image(18, 17), frame_image(30)]
    problems = gates.gpu_frame_problems(rows, lagging)
    assert any("frame 18" in problem and "marker" in problem for problem in problems)
    # Identical captures for different frames are rejected even if every pixel check passes.
    duplicate = [frame_image(6), frame_image(18), frame_image(30)]
    for image in duplicate:
        image["sha256"] = "same"
    assert "captures of different frames are identical" in gates.gpu_frame_problems(rows, duplicate)


@pytest.mark.skipif(sys.platform != "win32", reason="Windows desktop observation")
def test_observer_flags_brief_windows_and_foreground_steals():
    """The negative self-tests of the gate: tiny helper windows of about 70 ms."""
    try:
        observer = rah_gpu.WindowObserver()
    except RuntimeError:
        pytest.skip("no interactive desktop access for the window observer")
    try:
        problems = rah_gpu.negative_selftests(observer, gates.gpu_launch)
    finally:
        report = observer.close()
    assert problems == []
    assert rah_gpu.expect_selftests(report) == []
    assert report.violations["selftest-window"] == ["visible window intersects monitor"]
    assert "foreground window" in report.violations["selftest-foreground"]
    assert "selftest-control" not in report.violations
