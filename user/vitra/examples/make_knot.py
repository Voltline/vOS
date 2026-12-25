#!/usr/bin/env python3
"""make_knot.py OUT.obj - writes a (2, 3) torus knot tube as a Wavefront OBJ with normals.
An original model for vitra_obj, generated at build time."""
import math
import sys

P, Q = 2, 3
RINGS, SIDES = 240, 18
TUBE = 0.28


def curve(t):
    r = 2.0 + math.cos(Q * t)
    return (r * math.cos(P * t), r * math.sin(P * t), -math.sin(Q * t))


def sub(a, b): return (a[0] - b[0], a[1] - b[1], a[2] - b[2])
def cross(a, b): return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])


def norm(a):
    n = math.sqrt(a[0] ** 2 + a[1] ** 2 + a[2] ** 2) or 1.0
    return (a[0] / n, a[1] / n, a[2] / n)


def main():
    out = [f"# A ({P}, {Q}) torus knot: {RINGS} rings of {SIDES} vertices (make_knot.py)"]
    normals = []
    for i in range(RINGS):
        t = 2 * math.pi * i / RINGS
        c = curve(t)
        tangent = norm(sub(curve(t + 1e-3), curve(t - 1e-3)))
        side = norm(cross(tangent, (0.0, 0.0, 1.0)))
        up = cross(side, tangent)
        for j in range(SIDES):
            a = 2 * math.pi * j / SIDES
            n = tuple(math.cos(a) * side[k] + math.sin(a) * up[k] for k in range(3))
            out.append("v %.5f %.5f %.5f" % tuple(c[k] + TUBE * 2.2 * n[k] for k in range(3)))
            normals.append("vn %.5f %.5f %.5f" % n)
    out += normals
    for i in range(RINGS):
        for j in range(SIDES):
            a = i * SIDES + j + 1
            b = ((i + 1) % RINGS) * SIDES + j + 1
            c = ((i + 1) % RINGS) * SIDES + (j + 1) % SIDES + 1
            d = i * SIDES + (j + 1) % SIDES + 1
            out.append(f"f {a}//{a} {b}//{b} {c}//{c} {d}//{d}")
    with open(sys.argv[1], "w") as f:
        f.write("\n".join(out) + "\n")


if __name__ == "__main__":
    main()
