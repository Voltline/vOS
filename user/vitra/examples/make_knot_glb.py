#!/usr/bin/env python3
"""make_knot_glb.py OUT.glb - writes a (2, 3) torus knot tube as a glTF 2.0 binary (.glb)
with POSITION, NORMAL, and uint32 indices. Same geometry as make_knot.py."""
import json
import math
import struct
import sys

P, Q = 2, 3
RINGS, SIDES = 240, 18
TUBE = 0.28


def curve(t):
    r = 2.0 + math.cos(Q * t)
    return (r * math.cos(P * t), r * math.sin(P * t), -math.sin(Q * t))


def sub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def cross(a, b):
    return (
        a[1] * b[2] - a[2] * b[1],
        a[2] * b[0] - a[0] * b[2],
        a[0] * b[1] - a[1] * b[0],
    )


def norm(a):
    n = math.sqrt(a[0] ** 2 + a[1] ** 2 + a[2] ** 2) or 1.0
    return (a[0] / n, a[1] / n, a[2] / n)


def main():
    if len(sys.argv) != 2:
        sys.stderr.write("usage: make_knot_glb.py OUT.glb\n")
        sys.exit(2)

    pos_buf = bytearray()
    norm_buf = bytearray()
    pos_min = [math.inf, math.inf, math.inf]
    pos_max = [-math.inf, -math.inf, -math.inf]

    for i in range(RINGS):
        t = 2.0 * math.pi * i / RINGS
        c = curve(t)
        tangent = norm(sub(curve(t + 1e-3), curve(t - 1e-3)))
        side = norm(cross(tangent, (0.0, 0.0, 1.0)))
        up = cross(side, tangent)
        for j in range(SIDES):
            a = 2.0 * math.pi * j / SIDES
            n = tuple(math.cos(a) * side[k] + math.sin(a) * up[k] for k in range(3))
            p = tuple(c[k] + TUBE * 2.2 * n[k] for k in range(3))
            packed_p = struct.pack("<fff", p[0], p[1], p[2])
            fp = struct.unpack("<fff", packed_p)
            for k in range(3):
                if fp[k] < pos_min[k]:
                    pos_min[k] = fp[k]
                if fp[k] > pos_max[k]:
                    pos_max[k] = fp[k]
            pos_buf += packed_p
            norm_buf += struct.pack("<fff", n[0], n[1], n[2])

    idx_buf = bytearray()
    for i in range(RINGS):
        ni = (i + 1) % RINGS
        for j in range(SIDES):
            nj = (j + 1) % SIDES
            a = i * SIDES + j
            b = ni * SIDES + j
            c = ni * SIDES + nj
            d = i * SIDES + nj
            idx_buf += struct.pack("<6I", a, b, c, a, c, d)

    num_verts = RINGS * SIDES
    num_indices = RINGS * SIDES * 6

    pos_off = 0
    pos_len = len(pos_buf)
    norm_off = pos_off + pos_len
    norm_len = len(norm_buf)
    idx_off = norm_off + norm_len
    idx_len = len(idx_buf)

    bin_data = bytes(pos_buf + norm_buf + idx_buf)
    bin_raw_len = len(bin_data)
    bin_pad = (-bin_raw_len) % 4
    bin_chunk = bin_data + (b"\x00" * bin_pad)

    gltf = {
        "asset": {"version": "2.0", "generator": "make_knot_glb.py"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"mesh": 0, "name": "TorusKnot"}],
        "meshes": [
            {
                "name": "TorusKnot",
                "primitives": [
                    {
                        "attributes": {"POSITION": 0, "NORMAL": 1},
                        "indices": 2,
                        "mode": 4,
                    }
                ],
            }
        ],
        "buffers": [{"byteLength": bin_raw_len}],
        "bufferViews": [
            {"buffer": 0, "byteOffset": pos_off, "byteLength": pos_len, "target": 34962},
            {"buffer": 0, "byteOffset": norm_off, "byteLength": norm_len, "target": 34962},
            {"buffer": 0, "byteOffset": idx_off, "byteLength": idx_len, "target": 34963},
        ],
        "accessors": [
            {
                "bufferView": 0,
                "byteOffset": 0,
                "componentType": 5126,
                "count": num_verts,
                "type": "VEC3",
                "min": pos_min,
                "max": pos_max,
            },
            {
                "bufferView": 1,
                "byteOffset": 0,
                "componentType": 5126,
                "count": num_verts,
                "type": "VEC3",
            },
            {
                "bufferView": 2,
                "byteOffset": 0,
                "componentType": 5125,
                "count": num_indices,
                "type": "SCALAR",
            },
        ],
    }

    json_bytes = json.dumps(gltf, separators=(",", ":")).encode("utf-8")
    json_pad = (-len(json_bytes)) % 4
    json_chunk = json_bytes + (b" " * json_pad)

    total_length = 12 + 8 + len(json_chunk) + 8 + len(bin_chunk)
    header = struct.pack("<III", 0x46546C67, 2, total_length)
    json_hdr = struct.pack("<II", len(json_chunk), 0x4E4F534A)
    bin_hdr = struct.pack("<II", len(bin_chunk), 0x004E4942)

    with open(sys.argv[1], "wb") as f:
        f.write(header)
        f.write(json_hdr)
        f.write(json_chunk)
        f.write(bin_hdr)
        f.write(bin_chunk)


if __name__ == "__main__":
    main()
