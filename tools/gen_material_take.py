#!/usr/bin/env python3
"""Multi-material CFXT0001 test take: rockfall caught by Jersey barriers behind a timber fence.

  python3 tools/gen_material_take.py [--out examples/volume_dust_test/assets]

Writes alpine_props.cgeo (UV-mapped parts) and alpine_mixed.cfxtake, whose bodies carry the
CLEVERFX_V3_CONTRACT material_id convention:

  0 granite boulders   1 mossy boulders   2 fence timber   3 concrete Jersey barriers

Play it with `take(..., materials = mats(granite, moss, timber, concrete), upAxis = "y")`.
The take is +Y up (clever-sim's convention); in CleverFX's Z-up world a take point
(x, y, z) lands at (x, -z, y). Boulders drop off the cliff at world y ~ 9-11, bounce, roll toward
the camera (-Y) and fetch up against the barrier row at world y = 4; the fence stands in front.
Motion is kinematic: it only has to look plausible and exercise per-body materials.
"""
import argparse
import json
import math
import random
import struct
from pathlib import Path

from gen_test_takes import VISIBLE, SLEEPING, align16, quat_axis, write_take

GRANITE, MOSS, TIMBER, CONCRETE = 0, 1, 2, 3


def planar_uv(p, n):
    """Box projection by the dominant normal axis, 1 UV unit per metre."""
    ax = max(range(3), key=lambda k: abs(n[k]))
    if ax == 0:
        return (p[2] * (1 if n[0] > 0 else -1), p[1])
    if ax == 1:
        return (p[0], p[2])
    return (p[0] * (1 if n[2] < 0 else -1), p[1])


def face_normal(a, b, c):
    e1 = [b[k] - a[k] for k in range(3)]
    e2 = [c[k] - a[k] for k in range(3)]
    n = [e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]]
    ln = math.sqrt(sum(x * x for x in n)) or 1.0
    return [x / ln for x in n]


def box(hx, hy, hz):
    """Flat-shaded box: rows of (p, n, uv) per triangle corner."""
    rows = []
    for ax in range(3):
        for sgn in (-1, 1):
            u_ax, v_ax = [k for k in range(3) if k != ax]
            h = (hx, hy, hz)
            corners = []
            for du, dv in ((-1, -1), (1, -1), (1, 1), (-1, 1)):
                p = [0.0, 0.0, 0.0]
                p[ax], p[u_ax], p[v_ax] = sgn * h[ax], du * h[u_ax], dv * h[v_ax]
                corners.append(p)
            n = [0.0, 0.0, 0.0]
            n[ax] = float(sgn)
            quad = [(0, 1, 2), (0, 2, 3)] if sgn > 0 else [(0, 2, 1), (0, 3, 2)]
            # Keep the winding outward-facing whichever axes span the face.
            for tri in quad:
                pts = [corners[i] for i in tri]
                fn = face_normal(*pts)
                if sum(fn[k] * n[k] for k in range(3)) < 0:
                    pts = [pts[0], pts[2], pts[1]]
                rows.append([(tuple(p), tuple(n), planar_uv(p, n)) for p in pts])
    return rows


def jersey(length=3.0):
    """Jersey barrier: the F-shape profile in (z, y), extruded along x."""
    half = [(0.30, 0.0), (0.30, 0.075), (0.20, 0.33), (0.08, 0.81)]
    prof = half + [(-z, y) for z, y in reversed(half)]
    # Arc length along the profile drives V so the concrete texture follows the faces.
    arc = [0.0]
    for i in range(1, len(prof) + 1):
        arc.append(arc[-1] + math.dist(prof[i - 1], prof[i % len(prof)]))
    rows = []
    x0, x1 = -length / 2, length / 2
    for i in range(len(prof)):  # the last face closes the base
        (za, ya), (zb, yb) = prof[i], prof[(i + 1) % len(prof)]
        pa0, pa1 = (x0, ya, za), (x1, ya, za)
        pb0, pb1 = (x0, yb, zb), (x1, yb, zb)
        for tri in ((pa0, pa1, pb1), (pa0, pb1, pb0)):
            fn = face_normal(*tri)
            mid = [sum(p[k] for p in tri) / 3 for k in range(3)]
            if fn[1] * (mid[1] - 0.35) + fn[2] * mid[2] < 0:  # orient away from the core
                tri = (tri[0], tri[2], tri[1])
                fn = face_normal(*tri)
            uv = {pa0: (x0, arc[i]), pa1: (x1, arc[i]), pb0: (x0, arc[i + 1]), pb1: (x1, arc[i + 1])}
            rows.append([(p, tuple(fn), uv[p]) for p in tri])
    # End caps: fan over the convex profile.
    for x, sgn in ((x0, -1.0), (x1, 1.0)):
        c = (x, 0.35, 0.0)
        for i in range(len(prof)):
            a = (x, prof[i][1], prof[i][0])
            b = (x, prof[(i + 1) % len(prof)][1], prof[(i + 1) % len(prof)][0])
            tri = (c, a, b)
            if face_normal(*tri)[0] * sgn < 0:
                tri = (c, b, a)
            n = (sgn, 0.0, 0.0)
            rows.append([(p, n, (p[2], p[1])) for p in tri])
    return rows


def boulder(rng, radius):
    """Twice-subdivided jittered octahedron with smooth normals and box-projected UVs."""
    corners = [(1, 0, 0), (-1, 0, 0), (0, 1, 0), (0, -1, 0), (0, 0, 1), (0, 0, -1)]
    faces = [(0, 2, 4), (2, 1, 4), (1, 3, 4), (3, 0, 4), (2, 0, 5), (1, 2, 5), (3, 1, 5), (0, 3, 5)]
    pts = [tuple(float(x) for x in c) for c in corners]
    for _ in range(3):
        mid, nxt = {}, []

        def midpoint(a, b):
            key = (min(a, b), max(a, b))
            if key not in mid:
                p = [(pts[a][k] + pts[b][k]) * 0.5 for k in range(3)]
                ln = math.sqrt(sum(x * x for x in p))
                pts.append(tuple(x / ln for x in p))
                mid[key] = len(pts) - 1
            return mid[key]

        for a, b, c in faces:
            ab, bc, ca = midpoint(a, b), midpoint(b, c), midpoint(c, a)
            nxt += [(a, ab, ca), (ab, b, bc), (ca, bc, c), (ab, bc, ca)]
        faces = nxt
    stretch = [rng.uniform(0.75, 1.2), rng.uniform(0.6, 0.95), rng.uniform(0.8, 1.25)]
    lobes = [(rng.gauss(0, 1), rng.gauss(0, 1), rng.gauss(0, 1), rng.uniform(-0.12, 0.12)) for _ in range(5)]

    def shape(p):
        s = 1.0
        for lx, ly, lz, amp in lobes:
            ln = math.sqrt(lx * lx + ly * ly + lz * lz) or 1
            s += amp * max(0.0, (p[0] * lx + p[1] * ly + p[2] * lz) / ln) ** 3
        # Flattened facets: clamp against a few random planes for a fractured-granite look.
        return s

    verts = [tuple(p[k] * radius * stretch[k] * shape(p) for k in range(3)) for p in pts]
    planes = [(rng.gauss(0, 1), rng.gauss(0, 1), rng.gauss(0, 1)) for _ in range(6)]
    cut = []
    for v in verts:
        v = list(v)
        for px, py, pz in planes:
            ln = math.sqrt(px * px + py * py + pz * pz)
            d = (v[0] * px + v[1] * py + v[2] * pz) / ln
            lim = radius * 0.78
            if d > lim:
                v = [v[0] - (d - lim) * px / ln, v[1] - (d - lim) * py / ln, v[2] - (d - lim) * pz / ln]
        cut.append(tuple(v))
    verts = cut
    com = [sum(v[k] for v in verts) / len(verts) for k in range(3)]
    verts = [tuple(v[k] - com[k] for k in range(3)) for v in verts]
    acc = [[0.0, 0.0, 0.0] for _ in verts]
    for a, b, c in faces:
        fn = face_normal(verts[a], verts[b], verts[c])
        for i in (a, b, c):
            for k in range(3):
                acc[i][k] += fn[k]
    normals = []
    for n in acc:
        ln = math.sqrt(sum(x * x for x in n)) or 1.0
        normals.append(tuple(x / ln for x in n))
    rows = []
    for a, b, c in faces:
        fn = face_normal(verts[a], verts[b], verts[c])
        rows.append([(verts[i], normals[i], planar_uv(verts[i], fn)) for i in (a, b, c)])
    return rows, min(verts, key=lambda v: v[1])[1]


def write_cgeo(path, parts, materials):
    """parts: per part a list of triangles, each three (p, n, uv) about the part COM."""
    vert_rows, tri_rows, part_rows = [], [], []
    lo, hi = [1e30] * 3, [-1e30] * 3
    for part, material in zip(parts, materials):
        vo, to = len(vert_rows), len(tri_rows)
        for tri in part:
            base = len(vert_rows)
            for p, n, uv in tri:
                vert_rows.append((*p, *n, *uv))
                for k in range(3):
                    lo[k], hi[k] = min(lo[k], p[k]), max(hi[k], p[k])
            tri_rows.append((base, base + 1, base + 2))
        vc, tc = len(vert_rows) - vo, len(tri_rows) - to
        plo = [min(vert_rows[i][k] for i in range(vo, vo + vc)) for k in range(3)]
        part_rows.append((vo, vc, to, tc, 0.0, 0.0, 0.0, 500.0, 1.0, 1.0, 1.0, 0.2, *plo, material))
    with open(path, "wb") as f:
        f.write(struct.pack("<8s8I6f", b"CGEO0001", 1, 2, len(vert_rows), len(tri_rows), 0,
                            len(part_rows), 0, 0, *lo, *hi))
        align16(f)
        for row in vert_rows:
            f.write(struct.pack("<8f", *row))
        align16(f)
        for row in tri_rows:
            f.write(struct.pack("<3I", *row))
        align16(f)
        for row in part_rows:
            f.write(struct.pack("<4I4f3ff3fI", *row))
        align16(f)
    return len(vert_rows), len(tri_rows)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out", default="examples/volume_dust_test/assets")
    ap.add_argument("--seed", type=int, default=11)
    ap.add_argument("--fps", type=int, default=30)
    ap.add_argument("--seconds", type=float, default=4.0)
    args = ap.parse_args()
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    rng = random.Random(args.seed)

    # Parts: 0 barrier, 1 post, 2 rail, 3.. boulders.
    parts, part_mats = [jersey(), box(0.07, 0.65, 0.07), box(1.3, 0.08, 0.03)], [CONCRETE, TIMBER, TIMBER]
    radii, bottoms = [], []
    for _ in range(8):
        r = rng.uniform(0.32, 0.62)
        rows, bottom = boulder(rng, r)
        parts.append(rows)
        part_mats.append(GRANITE)
        radii.append(r)
        bottoms.append(-bottom)
    nv, nt = write_cgeo(out / "alpine_props.cgeo", parts, part_mats)

    bodies, motions = [], []

    def still(p, q=(0, 0, 0, 1)):
        return lambda t: (p, q, VISIBLE | SLEEPING)

    # Concrete barrier row along x at world y = 4 (take z = -4); centroid sits mid-height.
    for i, x in enumerate((-6.1, -3.05, 0.0, 3.05, 6.1)):
        bodies.append((0, (1.5, 0.405, 0.3), 0, CONCRETE))
        motions.append(still((x, 0.36, -4.0), quat_axis(0, 1, 0, rng.uniform(-0.03, 0.03))))
    # Timber fence in front (world y = 1.2), left of centre: posts every 2.4 m, two rails.
    for i in range(5):
        x = -7.4 + 2.4 * i
        bodies.append((1, (0.07, 0.65, 0.07), 0, TIMBER))
        motions.append(still((x, 0.65, -1.2), quat_axis(rng.uniform(-1, 1), 0, rng.uniform(-1, 1), 0.04)))
    for i in range(4):
        x = -7.4 + 2.4 * i + 1.2
        for y in (0.45, 0.98):
            bodies.append((2, (1.3, 0.08, 0.03), 0, TIMBER))
            motions.append(still((x, y, -1.17), quat_axis(0, 0, 1, rng.uniform(-0.03, 0.03))))

    # Boulders: dropped off the cliff edge, bounce once, roll toward the camera and stop
    # against the barriers' back faces (world y = 4.3) or short of them.
    g = 9.81
    impacts = []
    for b in range(12):
        part = 3 + b % 8
        r, rest = radii[part - 3], bottoms[part - 3]
        material = MOSS if b % 3 == 1 else GRANITE
        grey = rng.randint(226, 255)
        tint = (grey << 24) | ((grey - rng.randint(0, 10)) << 16) | ((grey - rng.randint(4, 16)) << 8) | 0xFF
        bodies.append((part, (r, r, r), tint, material))
        x = rng.uniform(-6.5, 6.0)
        y_land = rng.uniform(8.0, 10.5)                     # world y where it lands
        y_stop = rng.uniform(4.35 + r, 6.6)                 # world y where it stops
        t0 = rng.uniform(0.0, 0.5)                          # drop time
        h0 = rng.uniform(4.0, 7.0)                          # drop height above its rest
        axis = (rng.uniform(-0.3, 0.3), 0.0, 1.0)

        def motion(t, x=x, y_land=y_land, y_stop=y_stop, t0=t0, h0=h0, rest=rest, r=r, axis=axis):
            fall = math.sqrt(2 * h0 / g)
            u = t - t0
            if u < 0:
                return ((x, rest + h0, -(y_land + 0.4)), (0, 0, 0, 1), VISIBLE)
            if u < fall:  # free fall, slight drift toward the camera
                return ((x, rest + h0 - 0.5 * g * u * u, -(y_land + 0.4 * (1 - u / fall))),
                        quat_axis(*axis, -0.6 * u), VISIBLE)
            u -= fall
            hop = 0.55  # one bounce
            dist_total = y_land - y_stop
            v0 = 4.2
            decel = v0 * v0 / (2 * dist_total)
            ts = v0 / decel
            s = v0 * min(u, ts) - 0.5 * decel * min(u, ts) ** 2
            height = max(0.0, 2.6 * u - 0.5 * g * u * u) if u < hop else 0.0
            ang = -0.6 * fall - s / r
            flags = VISIBLE | (SLEEPING if u > ts + 0.3 else 0)
            return ((x, rest + height, -(y_land - s)), quat_axis(*axis, ang), flags)

        motions.append(motion)
        # Dust: a puff where it lands (scaled by impact speed) and a small one where it stops.
        fall = math.sqrt(2 * h0 / g)
        v0, dist_total = 4.2, y_land - y_stop
        ts = v0 / (v0 * v0 / (2 * dist_total))
        impacts.append({"pos": [round(x, 3), round(y_land, 3), 0.15], "time": round(t0 + fall, 3),
                        "impulse": round(500.0 * r ** 3 * g * fall * 40, 1), "rise": 0.55, "drift": [0.35, -0.25],
                        "life": 2.6})
        impacts.append({"pos": [round(x, 3), round(y_stop, 3), 0.1], "time": round(t0 + fall + 0.7 * ts, 3),
                        "radius": round(0.45 + 0.6 * r, 3), "density": 0.5, "rise": 0.25, "life": 1.8})

    frames = []
    for fi in range(int(args.seconds * args.fps)):
        t = fi / args.fps
        frames.append([m(t) for m in motions])
    write_take(out / "alpine_mixed.cfxtake", bodies, frames, args.fps)
    # World-space (Z-up) impact table for `dustPuffs(DustPuffs(table = "alpine_impacts.json"))`.
    (out / "alpine_impacts.json").write_text(json.dumps({"impacts": impacts}, indent=1) + "\n")
    counts = [sum(1 for b in bodies if b[3] == m) for m in range(4)]
    print(f"wrote {out / 'alpine_props.cgeo'}: {len(parts)} parts, {nv} vertices, {nt} triangles")
    print(f"wrote {out / 'alpine_mixed.cfxtake'}: {len(bodies)} bodies (granite {counts[0]}, moss {counts[1]}, "
          f"timber {counts[2]}, concrete {counts[3]}), {len(frames)} frames @ {args.fps} fps")
    print(f"wrote {out / 'alpine_impacts.json'}: {len(impacts)} dust impacts")


if __name__ == "__main__":
    main()
