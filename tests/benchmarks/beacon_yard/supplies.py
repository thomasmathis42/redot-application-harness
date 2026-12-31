"""Deterministic original art and audio supplies for the Beacon Yard benchmark.

Standard library only. ``supplies()`` returns file name -> file bytes:
two 128x128 tileable RGB PNG textures and three mono 16-bit PCM WAV cues.
Every call returns identical bytes.
"""

import io
import math
import struct
import wave
import zlib

SIZE = 128
RATE = 44100


# --------------------------------------------------------------- helpers

def _hash(x: int, y: int, seed: int) -> float:
    n = (x * 374761393 + y * 668265263 + seed * 974711) & 0xFFFFFFFF
    n = ((n ^ (n >> 13)) * 1274126177) & 0xFFFFFFFF
    return ((n ^ (n >> 16)) & 0xFFFF) / 65535.0


def _noise(x: float, y: float, px: int, py: int, seed: int) -> float:
    """Value noise with px by py lattice cells across the tile; wraps."""
    fx, fy = x * px / SIZE, y * py / SIZE
    ix, iy = int(fx), int(fy)
    tx, ty = fx - ix, fy - iy
    tx, ty = tx * tx * (3 - 2 * tx), ty * ty * (3 - 2 * ty)
    x0, x1, y0, y1 = ix % px, (ix + 1) % px, iy % py, (iy + 1) % py
    top = _hash(x0, y0, seed) * (1 - tx) + _hash(x1, y0, seed) * tx
    bot = _hash(x0, y1, seed) * (1 - tx) + _hash(x1, y1, seed) * tx
    return top * (1 - ty) + bot * ty


def _fbm(x: float, y: float, seed: int) -> float:
    return sum(_noise(x, y, p, p, seed + p) * w
               for p, w in ((4, 0.45), (8, 0.28), (16, 0.17), (32, 0.10)))


def _png(pixel) -> bytes:
    raw = bytearray()
    for y in range(SIZE):
        raw.append(0)
        for x in range(SIZE):
            raw.extend(max(0, min(255, int(c + 0.5))) for c in pixel(x, y))

    def chunk(tag: bytes, data: bytes) -> bytes:
        return (struct.pack(">I", len(data)) + tag + data
                + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))

    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", SIZE, SIZE, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(bytes(raw), 9))
            + chunk(b"IEND", b""))


def _wav(samples, peak: float) -> bytes:
    """Normalise to ``peak``, apply short edge fades, encode mono PCM16."""
    n = len(samples)
    top = max(abs(s) for s in samples) or 1.0
    fade_in, fade_out = int(0.003 * RATE), int(0.02 * RATE)
    out = []
    for i, s in enumerate(samples):
        g = min(1.0, i / fade_in, (n - 1 - i) / fade_out)
        out.append(int(round(s / top * peak * g * 32767)))
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(RATE)
        w.writeframes(struct.pack("<%dh" % n, *out))
    return buf.getvalue()


# -------------------------------------------------------------- textures

def _tread(a: float, b: float, o: int) -> bool:
    return (abs((a + o * b) * 0.7071) < 4.6
            and abs((b - o * a) * 0.7071) < 1.5)


def _deck(x: int, y: int):
    """Slate deck plate: four bolted panels with a raised tread pattern."""
    shade = (_fbm(x, y, 11) - 0.5) * 34
    shade += (_noise(x, y, 2, 64, 23) - 0.5) * 12      # brushed streaks
    shade -= max(0.0, _fbm(x, y, 57) - 0.62) * 90      # oil stains
    u, v = x % 64, y % 64
    edge = min(u, 63 - u, v, 63 - v)
    if edge == 0:
        shade = -46 + shade * 0.3                      # seam groove
    elif u == 1 or v == 1:
        shade += 22                                    # lit bevel
    elif u == 62 or v == 62:
        shade -= 20                                    # shaded bevel
    bolt = None
    for cx in (10, 53):
        for cy in (10, 53):
            r = math.hypot(u - cx, v - cy)
            if r < 5.2:
                bolt = (r, u - cx, v - cy)
    if bolt:
        r, dx, dy = bolt
        if r < 3.4:
            shade = 30 - (dx + dy) * 6                 # domed head
            if abs(dx - dy) < 0.8 and r < 2.6:
                shade -= 44                            # driver slot
        else:
            shade -= 30 - (dx + dy) * 2                # recess ring
    elif edge >= 3:
        cu, cv = u // 16, v // 16
        if not (cu in (0, 3) and cv in (0, 3)):        # keep bolt corners clear
            a, b = u % 16 - 7.5, v % 16 - 7.5
            o = 1 if (x // 16 + y // 16) % 2 else -1
            if _tread(a, b, o):
                shade += 15 - (a + b) * 1.6
            elif _tread(a - 1, b - 1, o):
                shade -= 17                            # cast shadow
    return 70 + shade * 0.92, 80 + shade, 93 + shade * 1.06


def _hazard(x: int, y: int):
    """Yellow and charcoal diagonal safety stripes with wear and grime."""
    t = (x + y) % 64
    d = abs(((t + 16) % 64) - 32) - 16                 # <0 yellow, >0 charcoal
    k = max(0.0, min(1.0, 0.5 - d / 1.6))              # anti-aliased edge
    grime = _fbm(x, y, 5)
    scuff = _noise((x + y) % SIZE, (x - y) % SIZE, 2, 32, 71)
    wear = _fbm(x, y, 91) * 0.6 + _hash(x, y, 3) * 0.4
    yel = [240.0, 188.0, 30.0]
    drk = [40.0, 42.0, 47.0]
    sheen = (8 - abs(abs(d) - 8)) * 1.4                # soft mid-stripe gloss
    yel = [c + sheen for c in yel]
    drk = [c + sheen * 0.35 for c in drk]
    if abs(d) < 2.4 and abs(d) > 0.9:
        yel = [c * 0.86 for c in yel]                  # painted border line
        drk = [c * 0.8 for c in drk]
    if wear > 0.66 + 0.12 * (1 - scuff):
        yel = [150.0, 118.0, 44.0]                     # chipped paint
        drk = [66.0, 66.0, 68.0]
    rgb = [a * k + b * (1 - k) for a, b in zip(yel, drk)]
    m = 0.80 + grime * 0.30 - max(0.0, scuff - 0.6) * 0.45
    return [c * m + (_hash(x, y, 7) - 0.5) * 7 for c in rgb]


# ----------------------------------------------------------------- audio

def _pickup():
    """Bright two-note rising chime."""
    out = []
    for i in range(int(0.42 * RATE)):
        t = i / RATE
        s = 0.0
        for start, freq, gain in ((0.0, 1318.5, 0.8), (0.085, 1975.5, 1.0)):
            q = t - start
            if q >= 0:
                env = min(1.0, q / 0.004) * math.exp(-q * 13)
                w = 2 * math.pi * freq * q
                s += gain * env * (math.sin(w) + 0.32 * math.sin(2 * w)
                                   + 0.12 * math.sin(3.01 * w))
        out.append(s)
    return out


def _impact():
    """Heavy thud: falling sine body plus a filtered noise crack."""
    out, seed, low = [], 0x2545F491, 0.0
    for i in range(int(0.30 * RATE)):
        t = i / RATE
        phase = 2 * math.pi * (46 * t + 135 / 30 * (1 - math.exp(-30 * t)))
        body = math.sin(phase) * math.exp(-t * 15)
        seed = (seed * 1664525 + 1013904223) & 0xFFFFFFFF
        low += 0.28 * ((seed >> 8) / 8388607.5 - 1.0 - low)
        crack = low * math.exp(-t * 48) * 1.3
        out.append(math.tanh(1.6 * (body + crack)))
    return out


def _beacon():
    """Rising power-up sweep that settles into a shimmering fifth."""
    out, phase = [], 0.0
    for i in range(int(1.0 * RATE)):
        t = i / RATE
        freq = 330.0 * 2 ** (min(t, 0.36) / 0.36)
        phase += 2 * math.pi * freq / RATE
        bloom = min(1.0, t / 0.36)
        trem = 1 + 0.35 * math.sin(2 * math.pi * 9 * t)
        s = math.sin(phase) + 0.25 * math.sin(2 * phase)
        s += bloom * 0.55 * math.sin(1.5 * phase)
        s += bloom * bloom * 0.30 * trem * math.sin(3 * phase)
        env = min(1.0, t / 0.015) * (1.0 if t < 0.45 else math.exp(-(t - 0.45) * 6.5))
        out.append(s * env)
    return out


def supplies() -> dict[str, bytes]:
    return {
        "deck.png": _png(_deck),
        "hazard.png": _png(_hazard),
        "pickup.wav": _wav(_pickup(), 0.60),
        "impact.wav": _wav(_impact(), 0.848),
        "beacon.wav": _wav(_beacon(), 0.60),
    }
