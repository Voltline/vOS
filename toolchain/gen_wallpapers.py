#!/usr/bin/env python3
"""Generate 4 original smooth binary PPM (P6) wallpapers for /usr/share/vos/wallpapers."""

import argparse
import math
import os


W, H = 800, 500


def clamp(v: float) -> int:
    if v <= 0.0:
        return 0
    if v >= 255.0:
        return 255
    return int(v + 0.5)


def mix(a, b, t: float):
    t = max(0.0, min(1.0, t))
    return (a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t, a[2] + (b[2] - a[2]) * t)


def gen_dusk():
    buf = bytearray(W * H * 3)
    idx = 0
    for y in range(H):
        v = y / (H - 1)
        for x in range(W):
            u = x / (W - 1)
            base = mix((20, 26, 56), (92, 54, 96), v ** 0.9)
            base = mix(base, (226, 134, 94), max(0.0, (v - 0.50) * 2.0) ** 1.4)
            dx, dy = (u - 0.62) * 1.3, (v - 0.72) * 1.8
            glow = math.exp(-(dx * dx + dy * dy) * 3.8)
            c = mix(base, (255, 206, 148), glow * 0.45)
            wave = 0.78 + 0.045 * math.sin(u * 5.2 + 0.6) + 0.02 * math.sin(u * 11.0)
            if v > wave:
                c = mix(c, (16, 20, 38), min(1.0, (v - wave) * 18.0) * 0.75)
            buf[idx] = clamp(c[0])
            buf[idx + 1] = clamp(c[1])
            buf[idx + 2] = clamp(c[2])
            idx += 3
    return buf


def gen_aurora():
    buf = bytearray(W * H * 3)
    idx = 0
    for y in range(H):
        v = y / (H - 1)
        for x in range(W):
            u = x / (W - 1)
            c = mix((11, 17, 34), (20, 34, 62), v)
            r1 = 0.36 + 0.14 * math.sin(u * 4.5 + 0.4)
            b1 = math.exp(-((v - r1) * 6.5) ** 2)
            c = mix(c, (52, 211, 173), b1 * 0.55)
            r2 = 0.54 + 0.12 * math.cos(u * 3.6 - 0.7)
            b2 = math.exp(-((v - r2) * 5.5) ** 2)
            c = mix(c, (118, 92, 238), b2 * 0.52)
            r3 = 0.25 + 0.09 * math.sin(u * 6.0 + 1.8)
            b3 = math.exp(-((v - r3) * 8.0) ** 2)
            c = mix(c, (56, 189, 248), b3 * 0.35)
            buf[idx] = clamp(c[0])
            buf[idx + 1] = clamp(c[1])
            buf[idx + 2] = clamp(c[2])
            idx += 3
    return buf


def gen_ocean():
    buf = bytearray(W * H * 3)
    idx = 0
    for y in range(H):
        v = y / (H - 1)
        for x in range(W):
            u = x / (W - 1)
            c = mix((10, 40, 82), (26, 128, 166), v * 0.9)
            for layer, (freq, phase, amp, y0, col) in enumerate([
                (3.1, 0.2, 0.04, 0.38, (18, 86, 134)),
                (4.3, 1.5, 0.045, 0.54, (24, 114, 152)),
                (5.7, 2.8, 0.035, 0.70, (14, 72, 112)),
                (2.6, 0.9, 0.03, 0.84, (8, 42, 74)),
            ]):
                edge = y0 + amp * math.sin(u * freq + phase)
                if v > edge:
                    t = min(1.0, (v - edge) * 30.0)
                    c = mix(c, col, t * 0.82)
            buf[idx] = clamp(c[0])
            buf[idx + 1] = clamp(c[1])
            buf[idx + 2] = clamp(c[2])
            idx += 3
    return buf


def gen_dawn():
    buf = bytearray(W * H * 3)
    idx = 0
    for y in range(H):
        v = y / (H - 1)
        for x in range(W):
            u = x / (W - 1)
            c = mix((72, 68, 128), (192, 134, 164), min(1.0, v * 1.25))
            c = mix(c, (248, 204, 168), max(0.0, (v - 0.38) * 1.65) ** 1.1)
            dx, dy = (u - 0.35) * 1.2, (v - 0.78) * 1.6
            glow = math.exp(-(dx * dx + dy * dy) * 3.2)
            c = mix(c, (255, 238, 210), glow * 0.52)
            buf[idx] = clamp(c[0])
            buf[idx + 1] = clamp(c[1])
            buf[idx + 2] = clamp(c[2])
            idx += 3
    return buf


WALLPAPERS = {
    "dusk.ppm": gen_dusk,
    "aurora.ppm": gen_aurora,
    "ocean.ppm": gen_ocean,
    "dawn.ppm": gen_dawn,
}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("-o", "--out", default="build/wallpapers", help="output directory")
    args = parser.parse_args()
    os.makedirs(args.out, exist_ok=True)
    header = f"P6\n{W} {H}\n255\n".encode("ascii")
    for name, fn in WALLPAPERS.items():
        path = os.path.join(args.out, name)
        with open(path, "wb") as f:
            f.write(header)
            f.write(fn())
    print(f"Generated {len(WALLPAPERS)} wallpapers ({W}x{H} P6 PPM) in {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
