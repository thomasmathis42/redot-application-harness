"""Check the builder boundary and the delivered formats without an editor."""

import io
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import wave
import zipfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import rah_verify


def test_beacon_yard(tmp_path):
    target = tmp_path / "kit.zip"
    command = [sys.executable, "-B", str(ROOT / "tests/benchmarks/beacon_yard/prepare.py"), str(target)]
    made = subprocess.run(command, capture_output=True, check=True)
    assert subprocess.run(command + ["--check"], capture_output=True, check=True).stdout == made.stdout

    with zipfile.ZipFile(target) as kit:
        assert kit.namelist() == [
            "BRIEF.md", "RULES.md", "assets/courier.glb", "assets/deck.png", "assets/hazard.png",
            "assets/pickup.wav", "assets/impact.wav", "assets/beacon.wav",
        ]
        for name in kit.namelist():
            # Random PCM bytes can also match a machine path and block verified source delivery.
            data = kit.read(name)
            assert rah_verify.private_content(data, []) is None, name
            assert not re.search(rb"(?i)[a-z]:[\\/]|/[a-z]/", data), name
        model = kit.read("assets/courier.glb")
        magic, version, size, length, kind = struct.unpack_from("<4sIII4s", model)
        assert (magic, version, size, kind) == (b"glTF", 2, len(model), b"JSON")
        doc = json.loads(model[20:20 + length])
        assert len(doc["skins"][0]["joints"]) == 6
        assert {clip["name"] for clip in doc["animations"]} == {"Idle", "Walk"}
        for name in ("deck", "hazard"):
            image = kit.read(f"assets/{name}.png")
            assert image.startswith(b"\x89PNG\r\n\x1a\n")
            assert struct.unpack_from(">II", image, 16) == (128, 128)
        for name, frames in (("pickup", 18522), ("impact", 13230), ("beacon", 44100)):
            with wave.open(io.BytesIO(kit.read(f"assets/{name}.wav"))) as cue:
                assert cue.getparams()[:4] == (1, 2, 44100, frames)
                assert any(cue.readframes(frames))

    with zipfile.ZipFile(target, "a") as kit:
        kit.writestr("GAMEPLAY.md", b"unexpected evaluator file")
    modified = target.read_bytes()
    for args in (["--check"], []):
        assert subprocess.run(command + args, capture_output=True).returncode != 0
        assert target.read_bytes() == modified
