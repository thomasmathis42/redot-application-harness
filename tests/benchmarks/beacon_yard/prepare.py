"""Create or verify the exact builder handoff. Run this file directly."""

import argparse
import hashlib
import io
from pathlib import Path
import zipfile

from courier import courier_glb
from supplies import supplies


def make_kit() -> bytes:
    root = Path(__file__).parent
    entries = {name: (root / name).read_text(encoding="utf-8").encode("utf-8")
               for name in ("BRIEF.md", "RULES.md")}
    inputs = supplies()
    entries["assets/courier.glb"] = courier_glb()
    for name in ("deck.png", "hazard.png", "pickup.wav", "impact.wav", "beacon.wav"):
        entries["assets/" + name] = inputs[name]

    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, "w") as archive:
        for name, data in entries.items():
            # Fixed timestamps, permissions and platform. Store already encoded assets as-is.
            entry = zipfile.ZipInfo(name)
            entry.create_system = 3
            entry.external_attr = 0o100644 << 16
            archive.writestr(entry, data)
    return buffer.getvalue()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--check", action="store_true", help="compare an existing kit without writing")
    args = parser.parse_args()
    kit = make_kit()
    if not args.check:
        with args.output.open("xb") as stream:
            stream.write(kit)
    if args.output.read_bytes() != kit:
        parser.error("kit differs from the benchmark inputs")
    print(hashlib.sha256(kit).hexdigest(), args.output.name)
    with zipfile.ZipFile(io.BytesIO(kit)) as archive:
        for name in archive.namelist():
            print(hashlib.sha256(archive.read(name)).hexdigest(), name)


if __name__ == "__main__":
    main()
