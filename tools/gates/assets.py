"""Reusable generated assets and chunked upload helpers for editor gates."""

from __future__ import annotations

import base64
import hashlib
import json
import struct
import zlib

from .addons import addons_call, addons_require

CHUNK_BYTES = 1 << 20
LARGE_EXTRA_BYTES = (4 << 20) + (512 << 10)


def solid_png(rgb: tuple[int, int, int] = (255, 0, 0), size: int = 4) -> bytes:
    """Return an opaque RGB PNG of one solid colour."""
    def chunk(kind: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    row = b"\0" + bytes(rgb) * size
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(row * size)) + chunk(b"IEND", b""))


def textured_glb(*, large: bool = False, jpeg: bytes | None = None) -> bytes:
    """Return a +Z facing triangle with an embedded texture (red PNG by default).

    With large=True the binary buffer carries a genuine extra buffer view so the file is
    over 4 MiB and under 6 MiB while staying valid.
    """
    positions = struct.pack("<9f", -1, -1, 0, 1, -1, 0, 0, 1, 0)
    normals = struct.pack("<9f", 0, 0, 1, 0, 0, 1, 0, 0, 1)
    uvs = struct.pack("<6f", 0, 1, 1, 1, 0.5, 0)
    indices = struct.pack("<3H", 0, 1, 2) + bytes(2)
    parts = [positions, normals, uvs, indices, solid_png() if jpeg is None else jpeg]
    if large:
        parts.append(bytes((i * 31 + 7) & 0xFF for i in range(256)) * (LARGE_EXTRA_BYTES // 256))
    views, blob = [], b""
    for index, part in enumerate(parts):
        blob += b"\0" * (-len(blob) % 4)
        length = 6 if index == 3 else len(part)
        view = {"buffer": 0, "byteOffset": len(blob), "byteLength": length}
        if index < 3:
            view["target"] = 34962
        elif index == 3:
            view["target"] = 34963
        views.append(view)
        blob += part
    blob += b"\0" * (-len(blob) % 4)
    doc = {
        "asset": {"version": "2.0", "generator": "rah gate"},
        "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"name": "Triangle", "mesh": 0}],
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2},
                                    "indices": 3, "material": 0}]}],
        "materials": [{"name": "Red", "doubleSided": True,
                       "pbrMetallicRoughness": {"baseColorTexture": {"index": 0},
                                                "metallicFactor": 0.0, "roughnessFactor": 1.0}}],
        "textures": [{"sampler": 0, "source": 0}],
        "samplers": [{"magFilter": 9728, "minFilter": 9728}],
        "images": [{"bufferView": 4, "mimeType": "image/png" if jpeg is None else "image/jpeg"}],
        "accessors": [
            {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
             "min": [-1, -1, 0], "max": [1, 1, 0]},
            {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"},
            {"bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC2"},
            {"bufferView": 3, "componentType": 5123, "count": 3, "type": "SCALAR"},
        ],
        "bufferViews": views,
        "buffers": [{"byteLength": len(blob)}],
    }
    return build_glb(doc, blob)


def animated_glb() -> bytes:
    """Return a red +Z facing skinned strip with bones Root and Tip and clips Slide and Tilt.

    The strip spans x -0.5..0.5 and y 0..2 at z 0. The bottom row follows Root, the top row
    follows Tip (a child of Root at y=1) and the middle row is shared equally. Slide moves
    Tip along x from 0 to 1 and back at 0, 0.5 and 1 seconds, keeping y=1. Tilt turns Tip
    45 degrees around Z and back over the same times.
    """
    rows = (0.0, 1.0, 2.0)
    positions = b"".join(struct.pack("<3f", x, y, 0) for y in rows for x in (-0.5, 0.5))
    normals = struct.pack("<3f", 0, 0, 1) * 6
    joints = struct.pack("<4H", 0, 0, 0, 0) * 2 + struct.pack("<4H", 0, 1, 0, 0) * 2 + struct.pack("<4H", 1, 0, 0, 0) * 2
    weights = struct.pack("<4f", 1, 0, 0, 0) * 2 + struct.pack("<4f", 0.5, 0.5, 0, 0) * 2 + struct.pack("<4f", 1, 0, 0, 0) * 2
    indices = struct.pack("<12H", 0, 1, 3, 0, 3, 2, 2, 3, 5, 2, 5, 4)
    inverse_binds = struct.pack("<16f", 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1) + struct.pack(
        "<16f", 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, -1, 0, 1)
    times = struct.pack("<3f", 0, 0.5, 1)
    slide = struct.pack("<9f", 0, 1, 0, 1, 1, 0, 0, 1, 0)
    sin_half, cos_half = 0.3826834323650898, 0.9238795325112867  # Of 22.5 degrees: a 45 degree turn.
    tilt = struct.pack("<12f", 0, 0, 0, 1, 0, 0, sin_half, cos_half, 0, 0, 0, 1)
    targets = (34962, 34962, 34962, 34962, 34963, None, None, None, None)
    views, blob = [], b""
    for part, target in zip((positions, normals, joints, weights, indices, inverse_binds, times, slide, tilt), targets):
        blob += b"\0" * (-len(blob) % 4)
        view = {"buffer": 0, "byteOffset": len(blob), "byteLength": len(part)}
        if target is not None:
            view["target"] = target
        views.append(view)
        blob += part
    blob += b"\0" * (-len(blob) % 4)

    def clip(name: str, output: int, path: str) -> dict:
        return {"name": name, "samplers": [{"input": 6, "output": output, "interpolation": "LINEAR"}],
                "channels": [{"sampler": 0, "target": {"node": 1, "path": path}}]}

    doc = {
        "asset": {"version": "2.0", "generator": "rah gate"},
        "scene": 0, "scenes": [{"nodes": [0, 2]}],
        "nodes": [{"name": "Root", "children": [1]},
                  {"name": "Tip", "translation": [0, 1, 0]},
                  {"name": "Strip", "mesh": 0, "skin": 0}],
        "skins": [{"joints": [0, 1], "skeleton": 0, "inverseBindMatrices": 5}],
        "meshes": [{"name": "Strip", "primitives": [{
            "attributes": {"POSITION": 0, "NORMAL": 1, "JOINTS_0": 2, "WEIGHTS_0": 3},
            "indices": 4, "material": 0}]}],
        "materials": [{"name": "Red", "doubleSided": True, "emissiveFactor": [1, 0, 0],
                       "pbrMetallicRoughness": {"baseColorFactor": [1, 0, 0, 1],
                                                "metallicFactor": 0.0, "roughnessFactor": 1.0}}],
        "animations": [clip("Slide", 7, "translation"), clip("Tilt", 8, "rotation")],
        "accessors": [
            {"bufferView": 0, "componentType": 5126, "count": 6, "type": "VEC3",
             "min": [-0.5, 0, 0], "max": [0.5, 2, 0]},
            {"bufferView": 1, "componentType": 5126, "count": 6, "type": "VEC3"},
            {"bufferView": 2, "componentType": 5123, "count": 6, "type": "VEC4"},
            {"bufferView": 3, "componentType": 5126, "count": 6, "type": "VEC4"},
            {"bufferView": 4, "componentType": 5123, "count": 12, "type": "SCALAR"},
            {"bufferView": 5, "componentType": 5126, "count": 2, "type": "MAT4"},
            {"bufferView": 6, "componentType": 5126, "count": 3, "type": "SCALAR", "min": [0], "max": [1]},
            {"bufferView": 7, "componentType": 5126, "count": 3, "type": "VEC3"},
            {"bufferView": 8, "componentType": 5126, "count": 3, "type": "VEC4"},
        ],
        "bufferViews": views,
        "buffers": [{"byteLength": len(blob)}],
    }
    return build_glb(doc, blob)


def glb_document(data: bytes) -> tuple[dict, bytes]:
    """Split a GLB into its JSON document and binary chunk."""
    length, = struct.unpack_from("<I", data, 12)
    doc = json.loads(data[20:20 + length])
    return doc, data[28 + length:]


def build_glb(doc: dict, blob: bytes) -> bytes:
    raw = json.dumps(doc, separators=(",", ":")).encode()
    raw += b" " * (-len(raw) % 4)
    return (struct.pack("<4sII", b"glTF", 2, 28 + len(raw) + len(blob)) + struct.pack("<I4s", len(raw), b"JSON")
            + raw + struct.pack("<I4s", len(blob), b"BIN\0") + blob)


def chunk_args(path: str, data: bytes, start: int, size: int = CHUNK_BYTES, **overrides) -> dict:
    args = {"path": path, "base64": base64.b64encode(data[start:start + size]).decode("ascii"),
            "offset": start, "total_bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}
    args.update(overrides)
    return args


def stage_upload(client) -> dict:
    """Leave a partial upload in memory and return the continuation for a different editor."""
    data = textured_glb()
    path = "res://unfinished.glb"
    reply = addons_call(client, "asset_import_chunk", chunk_args(path, data, 0, 100))
    addons_require(reply["complete"] is False and reply["next_offset"] == 100 and reply["transaction"] is None,
                   "could not stage an unfinished upload")
    return chunk_args(path, data, 100)


def upload_asset(client, path: str, data: bytes, chunk: int = CHUNK_BYTES) -> dict:
    """Upload data through asset_import_chunk and return the final receipt."""
    offset = 0
    while True:
        reply = addons_call(client, "asset_import_chunk", chunk_args(path, data, offset, chunk))
        end = min(offset + chunk, len(data))
        addons_require(reply.get("next_offset") == end, "chunk next_offset differs")
        if end >= len(data):
            addons_require(reply.get("complete") is True and reply.get("sha256") == hashlib.sha256(data).hexdigest()
                           and reply.get("transaction"), "final chunk receipt differs")
            return reply
        addons_require(reply.get("complete") is False and reply["transaction"] is None,
                       "intermediate chunk receipt differs")
        offset = end
