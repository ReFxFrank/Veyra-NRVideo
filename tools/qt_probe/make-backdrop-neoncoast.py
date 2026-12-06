"""Neon Coast backdrops (fork): backdrop-neoncoast.png, backdrop-neoncoast-strong.png and the
glass panels' corner glow glass-glow.png, written to qml/Veyra (or argv[1]).

Modelled on make-backdrop-dusk.py (vertical sky ramp + soft elliptical glows + luma-preserving
grain, fixed seeds, 1280x800 RGB), but standard-library only (zlib PNG writer, no numpy/PIL), so
it runs on a bare Python 3. Colours only, no imagery: cobalt night at the top, fading through
violet into a magenta glow, with a thin burnt-orange horizon band at the bottom.

Run from the repository root:  py -3.11 -I tools/qt_probe/make-backdrop-neoncoast.py
"""
import math, os, random, struct, sys, zlib

W, H = 1280, 800
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join('qml', 'Veyra')

# Vertical ramp (position 0 = top): cobalt night -> deep cobalt -> violet toward the horizon.
SKY = [(0.00, (5, 10, 30)), (0.40, (11, 20, 56)), (0.78, (24, 16, 66)), (1.00, (34, 14, 64))]
# (colour, centre x, centre y, radius x, radius y, amount) in units of the width/height.
GLOWS = [
    ((255, 46, 136), 0.55, 1.08, 0.70, 0.42, 0.20),   # magenta glow rising from the horizon
    ((61, 90, 254), 0.12, -0.08, 0.55, 0.45, 0.10),   # cobalt bloom in the upper left
    ((46, 230, 214), 0.92, 0.10, 0.30, 0.25, 0.035),  # a breath of teal, top right
]
# The thin burnt-orange horizon band: a narrow vertical Gaussian near the bottom edge.
BAND = ((255, 122, 47), 0.965, 0.022, 0.16)          # colour, centre y, sigma y, amount
SATURATION = 0.86
GRAIN = 0.55


def lerp(a, b, t):
    return a + (b - a) * t


def sky(y):
    for (p0, c0), (p1, c1) in zip(SKY, SKY[1:]):
        if y <= p1:
            t = (y - p0) / (p1 - p0)
            return [lerp(c0[i], c1[i], t) for i in range(3)]
    return list(SKY[-1][1])


def png(path, w, h, rows, channels):
    raw = b''.join(b'\x00' + bytes(r) for r in rows)
    def chunk(t, d):
        return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    ctype = 2 if channels == 3 else 6
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, ctype, 0, 0, 0))
                + chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))


def backdrop(name, strength, seed):
    rnd = random.Random(seed)
    base_gain = 1 + 0.18 * (strength - 1)
    rows, total, lo, hi = [], 0.0, 255, 0
    for yi in range(H):
        y = (yi + 0.5) / H
        base = [c * base_gain for c in sky(y)]
        band_w = math.exp(-((y - BAND[1]) ** 2) / (2 * BAND[2] ** 2)) * BAND[3] * strength
        row = bytearray(W * 3)
        for xi in range(W):
            x = (xi + 0.5) / W
            c = list(base)
            for col, cx, cy, rx, ry, amount in GLOWS:
                d2 = ((x - cx) / rx) ** 2 + ((y - cy) / ry) ** 2
                wgt = math.exp(-2.2 * d2) * amount * strength
                for i in range(3):
                    c[i] += (col[i] - c[i]) * wgt
            for i in range(3):
                c[i] += (BAND[0][i] - c[i]) * band_w
            # Luma-preserving desaturation (Rec.709), as the dusk generator does.
            luma = 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2]
            c = [luma + (v - luma) * SATURATION for v in c]
            g = GRAIN * (rnd.random() + rnd.random() - 1)   # triangular dither against banding
            for i in range(3):
                v = int(round(min(255.0, max(0.0, c[i] + g))))
                row[xi * 3 + i] = v
                total += v; lo = min(lo, v); hi = max(hi, v)
        rows.append(row)
    path = os.path.join(OUT, name)
    png(path, W, H, rows, 3)
    print(f'{path}: mean {total / (W * H * 3):.1f} min {lo} max {hi}')


def corner_glow(name='glass-glow.png', gw=200, gh=120, radius=14, peak=0.08):
    """Hot-pink radial glow in a panel's top-right corner, alpha <= peak, masked to the
    panel's rounded corner (Theme.rCard) so nothing leaks outside the arc."""
    rows = []
    cx, cy = gw, 0.0
    for yi in range(gh):
        row = bytearray(gw * 4)
        for xi in range(gw):
            px, py = xi + 0.5, yi + 0.5
            d = math.hypot((px - cx) / (gw * 0.85), (py - cy) / (gh * 0.95))
            a = peak * math.exp(-3.0 * d * d)
            # Outside the rounded corner: transparent (with a 1 px soft edge).
            ox, oy = gw - radius, radius
            if px > ox and py < oy:
                dist = math.hypot(px - ox, py - oy)
                a *= max(0.0, min(1.0, radius - dist + 0.5))
            row[xi * 4:xi * 4 + 4] = bytes((255, 61, 154, int(round(a * 255))))
        rows.append(row)
    path = os.path.join(OUT, name)
    png(path, gw, gh, rows, 4)
    print(f'{path}: {gw}x{gh} peak alpha {max(max(r[3::4]) for r in rows)}/255')


if __name__ == '__main__':
    backdrop('backdrop-neoncoast.png', 1.0, 20261206)
    backdrop('backdrop-neoncoast-strong.png', 1.7, 20261206)
    corner_glow()
