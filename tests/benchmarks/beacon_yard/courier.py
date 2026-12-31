"""Original low-poly courier robot as a skinned GLB with Idle and Walk clips.

Standalone, standard library only. The robot faces -Z with y up, stands on y=0 and is
about 1.55 units tall. The visor and chest lamp sit on the front, the cargo pack on the
back. Each box follows exactly one joint, so skinning stays rigid and import-safe.
"""
import json
import math
import struct

# Joints: index, name, parent, local translation (rest pose has no rotation or scale).
JOINTS = (("Root", None, (0, 0, 0)), ("Body", 0, (0, 0.62, 0)),
          ("LegL", 0, (0.16, 0.62, 0)), ("LegR", 0, (-0.16, 0.62, 0)),
          ("ArmL", 1, (0.36, 0.48, 0)), ("ArmR", 1, (-0.36, 0.48, 0)))

MATERIALS = (("Shell", (0.16, 0.62, 0.66), (0, 0, 0)),
             ("Frame", (0.18, 0.19, 0.22), (0, 0, 0)),
             ("Cargo", (0.95, 0.52, 0.12), (0, 0, 0)),
             ("Visor", (0.35, 0.95, 1.0), (0.2, 0.75, 0.85)))

# Boxes in rest-pose world space: (min, max, joint, material).
BOXES = (
    ((0.08, 0.08, -0.08), (0.24, 0.62, 0.08), 2, 1),     # left leg
    ((-0.24, 0.08, -0.08), (-0.08, 0.62, 0.08), 3, 1),   # right leg
    ((0.06, 0.0, -0.2), (0.26, 0.09, 0.11), 2, 2),       # left foot, toe forward
    ((-0.26, 0.0, -0.2), (-0.06, 0.09, 0.11), 3, 2),     # right foot
    ((-0.3, 0.6, -0.2), (0.3, 1.14, 0.2), 1, 0),         # torso
    ((-0.2, 1.16, -0.18), (0.2, 1.46, 0.18), 1, 0),      # head
    ((-0.15, 1.25, -0.2), (0.15, 1.37, -0.17), 1, 3),    # visor (front)
    ((-0.07, 0.9, -0.22), (0.07, 0.98, -0.19), 1, 3),    # chest lamp (front)
    ((-0.24, 0.68, 0.2), (0.24, 1.08, 0.38), 1, 2),      # cargo pack (back)
    ((-0.025, 1.46, 0.05), (0.025, 1.56, 0.1), 1, 1),    # antenna
    ((-0.05, 1.56, 0.03), (0.05, 1.6, 0.12), 1, 3),      # antenna tip
    ((0.3, 0.72, -0.07), (0.42, 1.12, 0.07), 4, 1),      # left arm
    ((-0.42, 0.72, -0.07), (-0.3, 1.12, 0.07), 5, 1),    # right arm
)

FACES = (((1, 0, 0), ((1, 0, 0), (1, 1, 0), (1, 1, 1), (1, 0, 1))),
         ((-1, 0, 0), ((0, 0, 1), (0, 1, 1), (0, 1, 0), (0, 0, 0))),
         ((0, 1, 0), ((0, 1, 1), (1, 1, 1), (1, 1, 0), (0, 1, 0))),
         ((0, -1, 0), ((0, 0, 0), (1, 0, 0), (1, 0, 1), (0, 0, 1))),
         ((0, 0, 1), ((1, 0, 1), (1, 1, 1), (0, 1, 1), (0, 0, 1))),
         ((0, 0, -1), ((0, 0, 0), (0, 1, 0), (1, 1, 0), (1, 0, 0))))


def _world(j):
    x = y = z = 0.0
    while j is not None:
        _, parent, (tx, ty, tz) = JOINTS[j]
        x, y, z, j = x + tx, y + ty, z + tz, parent
    return x, y, z


def _rot_x(deg):
    h = math.radians(deg) / 2
    return (math.sin(h), 0.0, 0.0, math.cos(h))


def _rot_z(deg):
    h = math.radians(deg) / 2
    return (0.0, 0.0, math.sin(h), math.cos(h))


def courier_glb() -> bytes:
    blob = bytearray()
    views, accessors = [], []

    def add(data, ctype, count, kind, target=None, bounds=None):
        blob.extend(b"\0" * (-len(blob) % 4))
        view = {"buffer": 0, "byteOffset": len(blob), "byteLength": len(data)}
        if target:
            view["target"] = target
        views.append(view)
        blob.extend(data)
        acc = {"bufferView": len(views) - 1, "componentType": ctype, "count": count, "type": kind}
        if bounds:
            acc["min"], acc["max"] = bounds
        accessors.append(acc)
        return len(accessors) - 1

    primitives = []
    for m in range(len(MATERIALS)):
        pos, nrm, jnt, wgt, idx = [], [], b"", b"", []
        for lo, hi, joint, mat in BOXES:
            if mat != m:
                continue
            for normal, corners in FACES:
                base = len(pos)
                for c in corners:
                    pos.append(tuple(hi[i] if c[i] else lo[i] for i in range(3)))
                    nrm.append(normal)
                    jnt += struct.pack("<4H", joint, 0, 0, 0)
                    wgt += struct.pack("<4f", 1, 0, 0, 0)
                idx += [base, base + 1, base + 2, base, base + 2, base + 3]
        bounds = ([min(p[i] for p in pos) for i in range(3)], [max(p[i] for p in pos) for i in range(3)])
        attrs = {
            "POSITION": add(b"".join(struct.pack("<3f", *p) for p in pos), 5126, len(pos), "VEC3", 34962, bounds),
            "NORMAL": add(b"".join(struct.pack("<3f", *n) for n in nrm), 5126, len(nrm), "VEC3", 34962),
            "JOINTS_0": add(jnt, 5123, len(pos), "VEC4", 34962),
            "WEIGHTS_0": add(wgt, 5126, len(pos), "VEC4", 34962),
        }
        indices = add(struct.pack("<%dH" % len(idx), *idx), 5123, len(idx), "SCALAR", 34963)
        primitives.append({"attributes": attrs, "indices": indices, "material": m})

    ibm = b""
    for j in range(len(JOINTS)):
        x, y, z = _world(j)
        ibm += struct.pack("<16f", 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -x, -y, -z, 1)
    ibm_acc = add(ibm, 5126, len(JOINTS), "MAT4")

    def clip(name, times, tracks):
        t_acc = add(struct.pack("<%df" % len(times), *times), 5126, len(times), "SCALAR",
                    bounds=([times[0]], [times[-1]]))
        samplers, channels = [], []
        for node, path, keys in tracks:
            width = len(keys[0])
            out = add(b"".join(struct.pack("<%df" % width, *k) for k in keys), 5126, len(keys),
                      "VEC3" if width == 3 else "VEC4")
            channels.append({"sampler": len(samplers), "target": {"node": node, "path": path}})
            samplers.append({"input": t_acc, "output": out, "interpolation": "LINEAR"})
        return {"name": name, "samplers": samplers, "channels": channels}

    rest_body = JOINTS[1][2]
    bob = lambda dy: (rest_body[0], rest_body[1] + dy, rest_body[2])
    idle = clip("Idle", (0.0, 1.0, 2.0), (
        (1, "translation", (bob(0), bob(0.025), bob(0))),
        (4, "rotation", (_rot_z(4), _rot_z(10), _rot_z(4))),
        (5, "rotation", (_rot_z(-4), _rot_z(-10), _rot_z(-4))),
    ))
    swing = (28, 0, -28, 0, 28)
    walk = clip("Walk", (0.0, 0.25, 0.5, 0.75, 1.0), (
        (2, "rotation", tuple(_rot_x(a) for a in swing)),
        (3, "rotation", tuple(_rot_x(-a) for a in swing)),
        (4, "rotation", tuple(_rot_x(-0.8 * a) for a in swing)),
        (5, "rotation", tuple(_rot_x(0.8 * a) for a in swing)),
        (1, "translation", (bob(0), bob(0.04), bob(0), bob(0.04), bob(0))),
    ))
    blob.extend(b"\0" * (-len(blob) % 4))

    nodes = []
    for j, (name, _, t) in enumerate(JOINTS):
        node = {"name": name, "translation": list(t)}
        kids = [k for k, joint in enumerate(JOINTS) if joint[1] == j]
        if kids:
            node["children"] = kids
        nodes.append(node)
    nodes.append({"name": "CourierMesh", "mesh": 0, "skin": 0})
    nodes.append({"name": "Courier", "children": [0, len(nodes) - 1]})

    doc = {
        "asset": {"version": "2.0", "generator": "beacon yard courier"},
        "scene": 0, "scenes": [{"name": "Courier", "nodes": [len(nodes) - 1]}],
        "nodes": nodes,
        "skins": [{"name": "CourierRig", "joints": list(range(len(JOINTS))), "skeleton": 0,
                   "inverseBindMatrices": ibm_acc}],
        "meshes": [{"name": "Courier", "primitives": primitives}],
        "materials": [{"name": n, "emissiveFactor": list(e),
                       "pbrMetallicRoughness": {"baseColorFactor": [*c, 1.0], "metallicFactor": 0.1,
                                                "roughnessFactor": 0.6}} for n, c, e in MATERIALS],
        "animations": [idle, walk],
        "accessors": accessors,
        "bufferViews": views,
        "buffers": [{"byteLength": len(blob)}],
    }
    raw = json.dumps(doc, separators=(",", ":")).encode()
    raw += b" " * (-len(raw) % 4)
    return (struct.pack("<4sII", b"glTF", 2, 28 + len(raw) + len(blob))
            + struct.pack("<I4s", len(raw), b"JSON") + raw
            + struct.pack("<I4s", len(blob), b"BIN\0") + bytes(blob))
