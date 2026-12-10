#!/usr/bin/env python3
"""Temporary CGEO0001 / CFXT0001 test-take generator for CleverFX take playback.

clever-sim (clever-world/packages/clever-sim) writes the real takes that the v2 example
scenes play. This tool writes byte-exact stand-ins (clever-world SPEC.md sections 1-2) for
when those are not on disk, and the larger synthetic loads used by the TLAS benchmark:

  out/takes/boulders_test.cgeo     126 jittered rock-shard parts (125 used by the rockfall take)
  out/takes/rockfall_test.cfxtake  1,000 fractured rock shards falling, bursting, settling
  out/takes/domino_test_10k.cfxtake 10,000 dominoes (100 x 100) toppling in a diagonal wave

Takes follow clever-sim's conventions: +Y up, poses at the part centre of mass, packed
0xRRGGBBAA body colours, 48-byte BodyPose48 frames with velocities, and a u64 frame index.
The motion is kinematic (no solver): it only has to look plausible and exercise the format.

  python3 tools/gen_test_takes.py [--out out/takes] [--rocks 1000] [--dominoes 10000]
"""
import argparse
import math
import random
import struct
from pathlib import Path

FLAG_VELOCITIES, FLAG_ACTIVE_MASK = 1, 2
VISIBLE, SLEEPING = 1, 2


def align16(f):
    pad = (-f.tell()) % 16
    f.write(b"\0" * pad)


# ── geometry ────────────────────────────────────────────────────────────────

def rock_part(rng, radius):
    """A jittered, once-subdivided octahedron: star-shaped, closed, flat-shaded."""
    corners = [(1, 0, 0), (-1, 0, 0), (0, 1, 0), (0, -1, 0), (0, 0, 1), (0, 0, -1)]
    faces = [(0, 2, 4), (2, 1, 4), (1, 3, 4), (3, 0, 4), (2, 0, 5), (1, 2, 5), (3, 1, 5), (0, 3, 5)]
    pts = [tuple(c) for c in corners]
    mid = {}

    def midpoint(a, b):
        key = (min(a, b), max(a, b))
        if key not in mid:
            p = [(pts[a][k] + pts[b][k]) * 0.5 for k in range(3)]
            n = math.sqrt(sum(x * x for x in p))
            pts.append(tuple(x / n for x in p))
            mid[key] = len(pts) - 1
        return mid[key]

    tris = []
    for a, b, c in faces:
        ab, bc, ca = midpoint(a, b), midpoint(b, c), midpoint(c, a)
        tris += [(a, ab, ca), (ab, b, bc), (ca, bc, c), (ab, bc, ca)]
    stretch = [rng.uniform(0.7, 1.25) for _ in range(3)]
    verts = [tuple(p[k] * radius * stretch[k] * rng.uniform(0.78, 1.12) for k in range(3)) for p in pts]
    com = [sum(v[k] for v in verts) / len(verts) for k in range(3)]
    verts = [tuple(v[k] - com[k] for k in range(3)) for v in verts]
    return verts, tris


def write_cgeo(path, parts):
    """parts: list of (verts, tris) with vertices about the part COM (origin)."""
    vert_rows, tri_rows, part_rows = [], [], []
    lo, hi = [1e30] * 3, [-1e30] * 3
    for verts, tris in parts:
        vo, to = len(vert_rows), len(tri_rows)
        vol = 0.0
        for a, b, c in tris:
            pa, pb, pc = verts[a], verts[b], verts[c]
            e1 = [pb[k] - pa[k] for k in range(3)]
            e2 = [pc[k] - pa[k] for k in range(3)]
            n = [e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]]
            ln = math.sqrt(sum(x * x for x in n)) or 1.0
            n = [x / ln for x in n]
            vol += sum(pa[k] * (pb[(k + 1) % 3] * pc[(k + 2) % 3] - pb[(k + 2) % 3] * pc[(k + 1) % 3])
                       for k in range(3)) / 6.0
            base = len(vert_rows)
            for p in (pa, pb, pc):  # flat shading: per-face vertices
                vert_rows.append((*p, *n, 0.0, 0.0))
                for k in range(3):
                    lo[k], hi[k] = min(lo[k], p[k]), max(hi[k], p[k])
            tri_rows.append((base, base + 1, base + 2))  # global indices, as clever-sim writes
        vc, tc = len(vert_rows) - vo, len(tri_rows) - to
        plo = [min(vert_rows[i][k] for i in range(vo, vo + vc)) for k in range(3)]
        volume = abs(vol) or 1e-3
        part_rows.append((vo, vc, to, tc, 0.0, 0.0, 0.0, 2700.0 * volume, 1.0, 1.0, 1.0, volume, *plo, 0))
    with open(path, "wb") as f:
        f.write(struct.pack("<8s8I6f", b"CGEO0001", 1, 2, len(vert_rows), len(tri_rows), 0,
                            len(part_rows), 0, 0, *lo, *hi))
        align16(f)
        for row in vert_rows:
            f.write(struct.pack("<8f", *row))
        align16(f)
        for row in tri_rows:
            f.write(struct.pack("<3I", *row))
        align16(f)  # no meshlets
        for row in part_rows:
            f.write(struct.pack("<4I4f3ff3fI", *row))
        align16(f)  # no bonds
    return len(vert_rows), len(tri_rows)


# ── takes ───────────────────────────────────────────────────────────────────

def quat_axis(ax, ay, az, angle):
    n = math.sqrt(ax * ax + ay * ay + az * az) or 1.0
    s = math.sin(angle * 0.5) / n
    return (ax * s, ay * s, az * s, math.cos(angle * 0.5))


def write_take(path, bodies, frames, fps):
    """bodies: (mesh_id, half_extents, color[, material_id]); frames: per frame (p, q, flags)."""
    n, nf = len(bodies), len(frames)
    dt = 1.0 / fps
    with open(path, "wb") as f:
        f.write(struct.pack("<8s8IQ16x", b"CFXT0001", 1, FLAG_VELOCITIES | FLAG_ACTIVE_MASK, n, nf,
                            fps, 1, 48, 0, 0))
        for i, (mesh, half, color, *material) in enumerate(bodies):
            f.write(struct.pack("<4I3fI", i, mesh, material[0] if material else 0, 2 if mesh else 0, *half, color))
        offsets = []
        for fi, poses in enumerate(frames):
            offsets.append(f.tell())
            nxt = frames[min(fi + 1, nf - 1)]
            prv = frames[max(fi - 1, 0)]
            block = bytearray(n * 48)
            for i, (p, q, flags) in enumerate(poses):
                a, b = prv[i][0], nxt[i][0]
                span = (min(fi + 1, nf - 1) - max(fi - 1, 0)) * dt or dt
                v = [(b[k] - a[k]) / span for k in range(3)]
                struct.pack_into("<3f4f3ffI", block, i * 48, *p, *q, *v, 1.0, flags)
            f.write(block)
        index = f.tell()
        for o in offsets:
            f.write(struct.pack("<Q", o))
        f.seek(40)
        f.write(struct.pack("<Q", index))


def rockfall(rng, n_rocks, n_parts, fps=60, seconds=4.0):
    shards_per_boulder = 50
    boulders = math.ceil(n_rocks / shards_per_boulder)
    bodies, sims = [], []
    for b in range(boulders):
        cx, cz = rng.uniform(-4.0, 4.0), rng.uniform(-6.0, 6.0)
        top = rng.uniform(3.0, 5.5)
        impact = math.sqrt(2.0 * top / 9.81)
        for s in range(min(shards_per_boulder, n_rocks - len(bodies))):
            # Shards start packed in a ~0.5 m ball and burst outward on impact.
            d = [rng.gauss(0, 1) for _ in range(3)]
            ln = math.sqrt(sum(x * x for x in d)) or 1.0
            d = [x / ln for x in d]
            r = 0.45 * rng.random() ** (1 / 3)
            start = (cx + d[0] * r, top + 0.5 + d[1] * r, cz + d[2] * r)
            burst = rng.uniform(1.5, 4.5)
            vel = (d[0] * burst + 1.2, abs(d[1]) * burst * 0.6 + 0.5, d[2] * burst)
            spin = (rng.gauss(0, 1), rng.gauss(0, 1), rng.gauss(0, 1), rng.uniform(4, 14))
            grey = rng.randint(96, 150)
            colour = (grey << 24) | ((grey - 6) << 16) | ((grey - 16) << 8) | 0xFF
            bodies.append((s % n_parts + 1, (0.1, 0.1, 0.1), colour))
            sims.append((start, impact, vel, spin, 0.06 + 0.05 * rng.random()))
    frames = []
    for fi in range(int(seconds * fps)):
        t = fi / fps
        poses = []
        for start, impact, vel, spin, rest in sims:
            if t < impact:
                p = (start[0], start[1] - 0.5 * 9.81 * t * t, start[2])
                angle = 0.0
            else:
                u = t - impact
                y0 = start[1] - 0.5 * 9.81 * impact * impact
                # Ballistic burst, then friction slide to rest on the ground plane.
                land = (vel[1] + math.sqrt(vel[1] ** 2 + 2 * 9.81 * max(y0 - rest, 0))) / 9.81
                ua = min(u, land)
                slide = max(u - land, 0.0)
                decay = (1 - math.exp(-3.0 * slide)) / 3.0
                p = (start[0] + vel[0] * (ua + decay * 0.3), max(y0 + vel[1] * ua - 4.905 * ua * ua, rest),
                     start[2] + vel[2] * (ua + decay * 0.3))
                angle = spin[3] * (ua + decay * 0.3)
            q = quat_axis(spin[0], spin[1], spin[2], angle)
            poses.append((p, q, VISIBLE | (SLEEPING if t > impact + 2.5 else 0)))
        frames.append(poses)
    return bodies, frames


def sunrise_colour(col, row, cols, rows):
    u, v = col / (cols - 1), row / (rows - 1)
    sun = (u - 0.5) ** 2 + ((v - 0.62) * 1.25) ** 2 < 0.045
    hill = v < 0.38 + 0.06 * math.sin(u * 7.0)
    if hill:
        r, g, b = 0x1A, 0x2B, 0x3F
    elif sun:
        r, g, b = 0xFF, 0xD4, 0x6F
    else:
        r = int(0xE0 * (1 - v) + 0x4A * v)
        g = int(0x7A * (1 - v) + 0x3A * v)
        b = int(0x6A * (1 - v) + 0x9A * v)
    return (r << 24) | (g << 16) | (b << 8) | 0xFF


def dominoes(n, fps=60, seconds=5.0):
    half = (0.023, 0.19, 0.068)
    cols = 100
    rows = math.ceil(n / cols)
    bodies, sims = [], []
    for i in range(n):
        row, col = divmod(i, cols)
        x, z = col * 0.111 + 0.2, 0.4 + row * 0.235
        bodies.append((0, half, sunrise_colour(col, row, cols, rows)))
        sims.append((x, z, 0.15 + col * 0.022 + row * 0.008))
    lean = math.radians(72.0)
    frames = []
    for fi in range(int(seconds * fps)):
        t = fi / fps
        poses = []
        for x, z, t0 in sims:
            u = min(max((t - t0) / 0.28, 0.0), 1.0)
            a = lean * u * u  # topples about its +x bottom edge, toward +x
            # Pivot at (x + half.x, 0): the centre swings about it.
            cx = x + half[0] - half[0] * math.cos(a) + half[1] * math.sin(a)
            cy = half[0] * math.sin(a) + half[1] * math.cos(a)
            q = quat_axis(0, 0, 1, -a)
            poses.append(((cx, cy, z), q, VISIBLE | (SLEEPING if u >= 1 else 0)))
        frames.append(poses)
    return bodies, frames


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out", default="out/takes")
    ap.add_argument("--rocks", type=int, default=1000)
    ap.add_argument("--dominoes", type=int, default=10000)
    ap.add_argument("--seed", type=int, default=7)
    args = ap.parse_args()
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    rng = random.Random(args.seed)
    n_parts = 125
    # Part 0 is unused by rock bodies (mesh ids 1..125) so a domino-style body table can share it.
    parts = [rock_part(rng, 0.11)] + [rock_part(rng, rng.uniform(0.06, 0.16)) for _ in range(n_parts)]
    nv, nt = write_cgeo(out / "boulders_test.cgeo", parts)
    print(f"wrote {out / 'boulders_test.cgeo'}: {len(parts)} parts, {nv} vertices, {nt} triangles")
    bodies, frames = rockfall(rng, args.rocks, n_parts)
    write_take(out / "rockfall_test.cfxtake", bodies, frames, 60)
    print(f"wrote {out / 'rockfall_test.cfxtake'}: {len(bodies)} bodies, {len(frames)} frames")
    bodies, frames = dominoes(args.dominoes)
    write_take(out / "domino_test_10k.cfxtake", bodies, frames, 60)
    print(f"wrote {out / 'domino_test_10k.cfxtake'}: {len(bodies)} bodies, {len(frames)} frames")


if __name__ == "__main__":
    main()
