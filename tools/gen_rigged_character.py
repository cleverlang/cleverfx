#!/usr/bin/env python3
"""Generate a rigged, skinned, morph-target humanoid as a standards-compliant glTF 2.0 .glb.

The layout follows what rigging services such as Tripo 3D export for a character:
  - one skinned mesh node (several primitives, one per PBR material) bound to `skins[0]`,
  - a joint hierarchy under a `root` node with inverseBindMatrices,
  - JOINTS_0 (u8 x4) + WEIGHTS_0 (f32 x4, sum 1),
  - morph targets with ARKit blendshape names in `mesh.extras.targetNames`,
  - a node-TRS animation clip (`idle_talk`: seated, breathing, gesturing, glancing).

Geometry is modelled as signed distance fields and meshed with naive surface nets:
a 2 mm head (face, hair, ears, a real mouth opening with cavity, teeth and tongue),
2.5 mm hands, and a 5 mm clothed body. The head's neck tucks inside the shirt collar and the
wrists inside the cuffs, the way garment pieces overlap in a production rig.

Requires numpy (e.g. Blender's bundled Python):
  python3 tools/gen_rigged_character.py out.glb [--duration 14]
"""

import argparse
import math
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from gltf_writer import ARRAY_BUFFER, ELEMENT_ARRAY_BUFFER, UBYTE, UINT, GltfBuilder, quat_axis, quat_mul  # noqa: E402

# ============================================================================ skeleton (glTF: +Y up, faces +Z,
# the character's left is +X). Bind rotations are identity, so local rotations act in parent axes.

ARM_DIR = np.array([math.cos(math.radians(-50)), math.sin(math.radians(-50)), 0.0])  # A-pose, 50 deg down

def _arm(side):
    s = 1.0 if side == "L" else -1.0
    d = ARM_DIR * np.array([s, 1, 1])
    shoulder = np.array([0.175 * s, 1.405, -0.01])
    elbow = shoulder + 0.285 * d
    wrist = elbow + 0.255 * d
    return shoulder, elbow, wrist, wrist + 0.17 * d

SH_L, EL_L, WR_L, HE_L = _arm("L")
SH_R, EL_R, WR_R, HE_R = _arm("R")

JOINTS = [  # name, parent, bind position (world)
    ("root", None, (0, 0, 0)),
    ("hips", "root", (0, 0.95, 0)),
    ("spine", "hips", (0, 1.06, -0.005)),
    ("chest", "spine", (0, 1.25, -0.01)),
    ("neck", "chest", (0, 1.455, -0.012)),
    ("head", "neck", (0, 1.565, 0.0)),
    ("eye_L", "head", (0.0315, 1.662, 0.0675)),
    ("eye_R", "head", (-0.0315, 1.662, 0.0675)),
    ("clavicle_L", "chest", (0.035, 1.425, 0.0)),
    ("upperarm_L", "clavicle_L", tuple(SH_L)),
    ("lowerarm_L", "upperarm_L", tuple(EL_L)),
    ("hand_L", "lowerarm_L", tuple(WR_L)),
    ("clavicle_R", "chest", (-0.035, 1.425, 0.0)),
    ("upperarm_R", "clavicle_R", tuple(SH_R)),
    ("lowerarm_R", "upperarm_R", tuple(EL_R)),
    ("hand_R", "lowerarm_R", tuple(WR_R)),
    ("upperleg_L", "hips", (0.092, 0.925, 0.0)),
    ("lowerleg_L", "upperleg_L", (0.092, 0.51, 0.012)),
    ("foot_L", "lowerleg_L", (0.092, 0.085, -0.02)),
    ("upperleg_R", "hips", (-0.092, 0.925, 0.0)),
    ("lowerleg_R", "upperleg_R", (-0.092, 0.51, 0.012)),
    ("foot_R", "lowerleg_R", (-0.092, 0.085, -0.02)),
]
JI = {n: i for i, (n, _, _) in enumerate(JOINTS)}
JPOS = {n: np.array(p, float) for n, _, p in JOINTS}

# Bone segments for skin weights (joint -> tip).
SEGMENTS = {
    "hips": (JPOS["hips"] + [0, -0.06, 0], JPOS["spine"]), "spine": (JPOS["spine"], JPOS["chest"]),
    "chest": (JPOS["chest"], JPOS["neck"] + [0, -0.03, 0]), "neck": (JPOS["neck"], JPOS["head"]),
    "head": (JPOS["head"], JPOS["head"] + [0, 0.2, 0]),
    "clavicle_L": (JPOS["clavicle_L"], SH_L), "upperarm_L": (SH_L, EL_L), "lowerarm_L": (EL_L, WR_L), "hand_L": (WR_L, HE_L),
    "clavicle_R": (JPOS["clavicle_R"], SH_R), "upperarm_R": (SH_R, EL_R), "lowerarm_R": (EL_R, WR_R), "hand_R": (WR_R, HE_R),
    "upperleg_L": (JPOS["upperleg_L"], JPOS["lowerleg_L"]), "lowerleg_L": (JPOS["lowerleg_L"], JPOS["foot_L"]),
    "foot_L": (JPOS["foot_L"], JPOS["foot_L"] + [0, -0.06, 0.17]),
    "upperleg_R": (JPOS["upperleg_R"], JPOS["lowerleg_R"]), "lowerleg_R": (JPOS["lowerleg_R"], JPOS["foot_R"]),
    "foot_R": (JPOS["foot_R"], JPOS["foot_R"] + [0, -0.06, 0.17]),
}

# ============================================================================ SDF primitives

def sd_ellipsoid(p, c, r):
    q = (p - c) / r
    k0 = np.linalg.norm(q, axis=1)
    k1 = np.linalg.norm(q / r, axis=1)
    return k0 * (k0 - 1.0) / np.maximum(k1, 1e-9)

def sd_cone(p, a, b, ra, rb):
    """Capsule with linearly varying radius (adequate for the gentle tapers used here)."""
    a, b = np.asarray(a, float), np.asarray(b, float)
    ba = b - a
    t = np.clip(((p - a) @ ba) / (ba @ ba), 0.0, 1.0)
    return np.linalg.norm(p - (a + t[:, None] * ba), axis=1) - (ra + (rb - ra) * t)

def smin(a, b, k):
    if k <= 0:
        return np.minimum(a, b)
    h = np.clip(0.5 + 0.5 * (b - a) / k, 0.0, 1.0)
    return b + (a - b) * h - k * h * (1.0 - h)

def smax(a, b, k):
    return -smin(-a, -b, k)

class Part:
    """A list of (sdf-fn, tag, blend, mode) evaluated in order; mode 'u' union, 's' subtract, 'i' intersect."""

    def __init__(self):
        self.items = []

    def add(self, fn, tag, k=0.0, mode="u"):
        self.items.append((fn, tag, k, mode))
        return self

    def eval(self, p, want_tag=False):
        d = None
        raw = []
        for fn, tag, k, mode in self.items:
            di = fn(p)
            if mode == "u":
                d = di if d is None else smin(d, di, k)
                raw.append((di, tag))
            elif mode == "s":
                d = smax(d, -di, k)
            else:
                d = smax(d, di, k)
        if not want_tag:
            return d
        dist = np.stack([r for r, _ in raw])
        tags = np.array([t for _, t in raw])
        return d, tags[np.argmin(dist, axis=0)]

E = lambda c, r: (lambda p: sd_ellipsoid(p, np.array(c, float), np.array(r, float)))
C = lambda a, b, ra, rb: (lambda p: sd_cone(p, a, b, ra, rb))

# ---------------------------------------------------------------------------- head (2 mm)

Y_LIP, Z_LIP = 1.5885, 0.100
MOUTH_BAG, MOUTH_BAG_R = np.array([0, Y_LIP - 0.004, 0.071]), np.array([0.025, 0.016, 0.023])
EYE_R = 0.0122
EYES = [JPOS["eye_L"], JPOS["eye_R"]]

def head_part():
    h = Part()
    h.add(E((0, 1.655, 0.002), (0.071, 0.095, 0.088)), "skin")                # cranium / face mass
    h.add(E((0, 1.678, -0.014), (0.076, 0.084, 0.090)), "skin", 0.02)         # skull back
    h.add(E((0, 1.600, 0.034), (0.054, 0.044, 0.060)), "skin", 0.022)         # jaw
    h.add(E((0, 1.576, 0.062), (0.023, 0.017, 0.030)), "skin", 0.016)         # chin
    for s in (1, -1):
        h.add(E((0.040 * s, 1.636, 0.058), (0.020, 0.013, 0.020)), "skin", 0.022)   # cheekbone
        h.add(E((0.075 * s, 1.645, -0.006), (0.011, 0.030, 0.020)), "skin", 0.004)  # ear
        h.add(E((0.028 * s, 1.681, 0.080), (0.021, 0.0065, 0.011)), "skin", 0.010)  # brow ridge
    h.add(C((0, 1.668, 0.086), (0, 1.633, 0.104), 0.0072, 0.0092), "skin", 0.010)   # nose bridge
    h.add(E((0, 1.628, 0.1045), (0.0122, 0.0108, 0.0115)), "skin", 0.007)          # nose tip
    for s in (1, -1):
        h.add(E((0.0115 * s, 1.625, 0.096), (0.0078, 0.0072, 0.0088)), "skin", 0.005)  # alar wings
    h.add(E((0, 1.5953, 0.0965), (0.0225, 0.0050, 0.0080)), "lips", 0.005)         # upper lip
    h.add(E((0, 1.5818, 0.0945), (0.0205, 0.0060, 0.0082)), "lips", 0.005)         # lower lip
    h.add(C((0, 1.565, -0.014), (0, 1.43, -0.018), 0.049, 0.055), "skin", 0.03)   # neck (tucks into collar)
    # Almond eye openings (the eyeballs sit inside) and the lip parting groove.
    for c in EYES:
        h.add(E(c + [0, 0.0005, 0.0125], (0.0165, 0.0080, 0.0150)), None, 0.003, "s")
    # The mouth: a slot through the lips into a bag inside the head, so the lips curl inward
    # into a closed cavity (one watertight surface; the jaw morph opens it).
    h.add(E(MOUTH_BAG, MOUTH_BAG_R), None, 0.004, "s")
    h.add(E((0, Y_LIP, 0.097), (0.0205, 0.0016, 0.022)), None, 0.002, "s")
    return h

def hair_part():
    """A cap standing proud of the cranium, cut by a hairline plane, with volume on top."""
    hairline = lambda p: ((p - np.array([0, 1.676, 0.0])) @ np.array([0, -0.55, 0.835]))
    h = Part()
    h.add(lambda p: np.maximum(sd_ellipsoid(p, np.array([0, 1.680, -0.012]), np.array([0.080, 0.098, 0.098])), hairline(p)),
          "hair")
    h.add(lambda p: np.maximum(sd_ellipsoid(p, np.array([0.006, 1.728, 0.020]), np.array([0.066, 0.048, 0.075])),
                               hairline(p) - 0.004), "hair", 0.012)
    return h

def brow_part():
    b = Part()
    for s in (1, -1):
        b.add(C((0.011 * s, 1.6885, 0.0875), (0.043 * s, 1.6860, 0.0785), 0.0028, 0.0018), "brow", 0.002)
    return b

# ---------------------------------------------------------------------------- hands (2.5 mm)

def hand_part(side):
    s = 1.0 if side == "L" else -1.0
    wr, he = (WR_L, HE_L) if side == "L" else (WR_R, HE_R)
    d = (he - wr) / np.linalg.norm(he - wr)
    side_v = np.array([0, 0, 1.0])                      # across the palm (palm faces the thigh)
    palm_n = np.cross(d, side_v) * s                     # points away from the body
    h = Part()
    h.add(C(wr - 0.05 * d, wr + 0.01 * d, 0.026, 0.024), "skin")                       # wrist (inside the cuff)
    pc = wr + 0.055 * d
    h.add(lambda p: sd_ellipsoid(p, pc, np.array([1, 1, 1.0])) if False else _oriented_ell(p, pc, d, side_v, (0.050, 0.040, 0.014)),
          "skin", 0.012)                                                                # palm
    for i, (off, length, r) in enumerate([(0.026, 0.085, 0.0085), (0.009, 0.095, 0.0088), (-0.009, 0.090, 0.0085),
                                          (-0.025, 0.072, 0.0075)]):
        base = wr + 0.095 * d + off * side_v
        mid = base + 0.55 * length * d - 0.010 * palm_n * -1
        tip = mid + 0.45 * length * (0.85 * d + 0.5 * -palm_n * -1) / np.linalg.norm(0.85 * d + 0.5 * palm_n)
        h.add(C(base, mid, r, r * 0.92), "skin", 0.006)
        h.add(C(mid, tip, r * 0.92, r * 0.8), "skin", 0.004)
    tb = wr + 0.03 * d + 0.03 * side_v - 0.006 * palm_n
    tm = tb + 0.045 * (0.6 * d + 0.7 * side_v)
    tt = tm + 0.035 * (0.9 * d + 0.3 * side_v)
    h.add(C(tb, tm, 0.012, 0.010), "skin", 0.010)
    h.add(C(tm, tt, 0.010, 0.0085), "skin", 0.004)
    return h

def _oriented_ell(p, c, u, v, r):
    w = np.cross(u, v)
    q = p - c
    local = np.stack([q @ u, q @ v, q @ w], axis=1)
    return sd_ellipsoid(local, np.zeros(3), np.array(r))

# ---------------------------------------------------------------------------- clothed body (5 mm)

def body_part():
    b = Part()
    # Trousers.
    b.add(E((0, 0.955, -0.005), (0.168, 0.125, 0.112)), "pants")
    for s in (1, -1):
        hip, knee, ankle = JPOS["upperleg_L"] * [s, 1, 1], JPOS["lowerleg_L"] * [s, 1, 1], JPOS["foot_L"] * [s, 1, 1]
        b.add(C(hip + [0.0, -0.02, 0], knee, 0.083, 0.056), "pants", 0.05)
        b.add(C(knee, ankle + [0, 0.035, 0], 0.056, 0.044), "pants", 0.02)
        # Shoes.
        b.add(E(ankle + [0, -0.032, 0.045], (0.047, 0.045, 0.118)), "shoe", 0.015)
        b.add(E(ankle + [0, -0.068, 0.048], (0.050, 0.012, 0.125)), "sole", 0.006)
    # Shirt: waist, chest, shoulders, sleeves, collar.
    b.add(E((0, 1.10, -0.004), (0.150, 0.125, 0.100)), "shirt", 0.06)
    b.add(E((0, 1.285, -0.010), (0.170, 0.150, 0.112)), "shirt", 0.07)
    for s in (1, -1):
        sh, el, wr = (SH_L, EL_L, WR_L) if s > 0 else (SH_R, EL_R, WR_R)
        b.add(E(sh + [-0.020 * s, -0.004, 0], (0.058, 0.050, 0.056)), "shirt", 0.05)
        b.add(C(sh, el, 0.054, 0.043), "shirt", 0.025)
        b.add(C(el, wr - 0.004 * (wr - el) / np.linalg.norm(wr - el), 0.043, 0.036), "shirt", 0.012)
    b.add(C((0, 1.425, -0.014), (0, 1.484, -0.012), 0.074, 0.070), "shirt", 0.03)          # crew neckline band
    b.add(C((0, 1.40, -0.016), (0, 1.52, -0.016), 0.060, 0.060), None, 0.012, "s")        # neck opening
    for s in (1, -1):                                                                      # cuff openings
        el, wr = (EL_L, WR_L) if s > 0 else (EL_R, WR_R)
        dd = (wr - el) / np.linalg.norm(wr - el)
        b.add(C(wr - 0.05 * dd, wr + 0.03 * dd, 0.029, 0.029), None, 0.004, "s")
    return b

# ============================================================================ surface nets

EDGES = [((0, 0, 0), (1, 0, 0)), ((0, 1, 0), (1, 1, 0)), ((0, 0, 1), (1, 0, 1)), ((0, 1, 1), (1, 1, 1)),
         ((0, 0, 0), (0, 1, 0)), ((1, 0, 0), (1, 1, 0)), ((0, 0, 1), (0, 1, 1)), ((1, 0, 1), (1, 1, 1)),
         ((0, 0, 0), (0, 0, 1)), ((1, 0, 0), (1, 0, 1)), ((0, 1, 0), (0, 1, 1)), ((1, 1, 0), (1, 1, 1))]

def surface_nets(part, lo, hi, h, chunk=1_500_000):
    lo, hi = np.array(lo, float), np.array(hi, float)
    n = np.ceil((hi - lo) / h).astype(int) + 1
    xs, ys, zs = (lo[i] + h * np.arange(n[i]) for i in range(3))
    grid = np.empty(n, np.float32)
    plane = n[1] * n[2]
    yy, zz = np.meshgrid(ys, zs, indexing="ij")
    yz = np.stack([yy.ravel(), zz.ravel()], axis=1)
    step = max(1, chunk // plane)
    for i0 in range(0, n[0], step):
        i1 = min(n[0], i0 + step)
        pts = np.concatenate([np.repeat(xs[i0:i1], plane)[:, None], np.tile(yz, (i1 - i0, 1))], axis=1)
        grid[i0:i1] = part.eval(pts).reshape(i1 - i0, n[1], n[2])
    inside = grid < 0
    cells = np.zeros(n - 1, np.uint8)
    for dx in (0, 1):
        for dy in (0, 1):
            for dz in (0, 1):
                cells += inside[dx:n[0] - 1 + dx, dy:n[1] - 1 + dy, dz:n[2] - 1 + dz]
    active = (cells > 0) & (cells < 8)
    ci = np.argwhere(active)
    index = -np.ones(n - 1, np.int32)
    index[tuple(ci.T)] = np.arange(len(ci))
    acc = np.zeros((len(ci), 3))
    cnt = np.zeros(len(ci))
    for a, b in EDGES:
        va = grid[ci[:, 0] + a[0], ci[:, 1] + a[1], ci[:, 2] + a[2]]
        vb = grid[ci[:, 0] + b[0], ci[:, 1] + b[1], ci[:, 2] + b[2]]
        m = (va < 0) != (vb < 0)
        t = va[m] / (va[m] - vb[m])
        pa = ci[m] + np.array(a)
        acc[m] += (pa + t[:, None] * (np.array(b) - np.array(a))) * h + lo
        cnt[m] += 1
    verts = acc / cnt[:, None]
    quads = []
    for axis in range(3):
        u, v = [k for k in range(3) if k != axis]
        sl = [slice(None)] * 3
        sl[axis] = slice(0, n[axis] - 1)
        a0 = inside[tuple(sl)]
        sl[axis] = slice(1, n[axis])
        a1 = inside[tuple(sl)]
        e = np.argwhere(a0 != a1)
        e = e[(e[:, u] >= 1) & (e[:, v] >= 1) & (e[:, u] < n[u] - 1) & (e[:, v] < n[v] - 1)]
        corners = []
        for du, dv in ((0, 0), (1, 0), (1, 1), (0, 1)):
            c = e.copy()
            c[:, u] -= 1 - du
            c[:, v] -= 1 - dv
            corners.append(index[c[:, 0], c[:, 1], c[:, 2]])
        q = np.stack(corners, axis=1)
        quads.append(q[(q >= 0).all(axis=1)])
    quads = np.concatenate(quads)
    tris = np.concatenate([quads[:, [0, 1, 2]], quads[:, [0, 2, 3]]])
    return verts, tris

def gradient(part, p, eps):
    g = np.zeros_like(p)
    for k in range(3):
        d = np.zeros(3)
        d[k] = eps
        g[:, k] = part.eval(p + d) - part.eval(p - d)
    n = np.linalg.norm(g, axis=1, keepdims=True)
    return g / np.maximum(n, 1e-12)

def finish(part, verts, tris, h):
    # Two projection steps onto the zero set, then SDF-gradient normals and outward winding.
    for _ in range(2):
        nrm = gradient(part, verts, h * 0.25)
        verts = verts - part.eval(verts)[:, None] * nrm
    nrm = gradient(part, verts, h * 0.25)
    a, b, c = verts[tris[:, 0]], verts[tris[:, 1]], verts[tris[:, 2]]
    fn = np.cross(b - a, c - a)
    flip = (fn * (nrm[tris[:, 0]] + nrm[tris[:, 1]] + nrm[tris[:, 2]])).sum(axis=1) < 0
    tris[flip] = tris[flip][:, [0, 2, 1]]
    area = np.linalg.norm(fn, axis=1)
    tris = tris[area > 1e-14]
    _, tags = part.eval((verts[tris[:, 0]] + verts[tris[:, 1]] + verts[tris[:, 2]]) / 3, want_tag=True)
    return verts, nrm, tris, tags

# ============================================================================ parametric pieces

def uv_sphere(c, r, rings=24, segs=32, axis_rot=None):
    verts, nrm, tris = [], [], []
    for i in range(rings + 1):
        th = math.pi * i / rings
        for j in range(segs):
            ph = 2 * math.pi * j / segs
            d = np.array([math.sin(th) * math.cos(ph), math.sin(th) * math.sin(ph), math.cos(th)])  # +Z pole = front
            verts.append(c + r * d)
            nrm.append(d)
    for i in range(rings):
        for j in range(segs):
            a = i * segs + j
            b = i * segs + (j + 1) % segs
            tris += [(a, b, a + segs), (b, b + segs, a + segs)]
    return np.array(verts), np.array(nrm), np.array(tris)

def shell(c, r, th0, th1, ph0, ph1, rings=10, segs=24):
    """Spherical patch around +Y-up eye: theta from +Y pole, phi around Y from +Z (front)."""
    verts, nrm, tris = [], [], []
    for i in range(rings + 1):
        th = th0 + (th1 - th0) * i / rings
        for j in range(segs + 1):
            ph = ph0 + (ph1 - ph0) * j / segs
            d = np.array([math.sin(th) * math.sin(ph), math.cos(th), math.sin(th) * math.cos(ph)])
            verts.append(c + r * d)
            nrm.append(d)
    w = segs + 1
    for i in range(rings):
        for j in range(segs):
            a = i * w + j
            tris += [(a, a + w, a + 1), (a + 1, a + w, a + w + 1)]
    return np.array(verts), np.array(nrm), np.array(tris)

def arc_band(y0, y1, z0, radius, half_angle, rings=3, segs=24):
    """A vertical band on a cylinder about +Y (teeth): front-facing normals."""
    verts, nrm, tris = [], [], []
    cz = z0 - radius
    for i in range(rings + 1):
        y = y0 + (y1 - y0) * i / rings
        for j in range(segs + 1):
            a = -half_angle + 2 * half_angle * j / segs
            d = np.array([math.sin(a), 0.0, math.cos(a)])
            verts.append(np.array([0, y, cz]) + radius * d)
            nrm.append(d)
    w = segs + 1
    for i in range(rings):
        for j in range(segs):
            a = i * w + j
            tris += [(a, a + 1, a + w), (a + 1, a + w + 1, a + w)]
    return np.array(verts), np.array(nrm), np.array(tris)

# ============================================================================ skin weights

CANDIDATES = {
    "head": ["head", "neck"], "neck": ["neck", "head", "chest"],
    "torso": ["hips", "spine", "chest", "neck", "clavicle_L", "clavicle_R", "upperarm_L", "upperarm_R"],
    "arm_L": ["chest", "clavicle_L", "upperarm_L", "lowerarm_L"], "arm_R": ["chest", "clavicle_R", "upperarm_R", "lowerarm_R"],
    "hand_L": ["lowerarm_L", "hand_L"], "hand_R": ["lowerarm_R", "hand_R"],
    "legs": ["hips", "spine", "upperleg_L", "lowerleg_L", "foot_L", "upperleg_R", "lowerleg_R", "foot_R"],
}

def seg_dist(p, a, b):
    ba = b - a
    t = np.clip(((p - a) @ ba) / (ba @ ba), 0, 1)
    return np.linalg.norm(p - (a + t[:, None] * ba), axis=1)

def weights_for(p, group, sigma=0.022):
    names = CANDIDATES[group]
    d = np.stack([seg_dist(p, *SEGMENTS[n]) for n in names], axis=1)
    w = np.exp(-(d - d.min(axis=1, keepdims=True)) / sigma)
    order = np.argsort(-w, axis=1)[:, :4]
    top = np.take_along_axis(w, order, axis=1)
    top[top < 0.02] = 0
    top /= top.sum(axis=1, keepdims=True)
    joints = np.array([JI[n] for n in names])[order]
    joints[top == 0] = 0
    if top.shape[1] < 4:  # fewer candidate bones than influences: pad with zero weights
        pad = 4 - top.shape[1]
        joints = np.concatenate([joints, np.zeros((len(p), pad), int)], axis=1)
        top = np.concatenate([top, np.zeros((len(p), pad))], axis=1)
    return joints, top

def body_groups(p):
    """Which candidate set a body vertex belongs to (by position relative to the skeleton)."""
    g = np.full(len(p), "torso", dtype=object)
    legs = p[:, 1] < 0.93 + 0.0 * p[:, 0]
    g[legs] = "legs"
    for s, side in ((1, "L"), (-1, "R")):
        sh = SH_L if s > 0 else SH_R
        arm = (s * p[:, 0] > s * sh[0] - 0.03) & (p[:, 1] < 1.47) & (p[:, 1] > 0.85) & ~legs
        # Points closer to the arm chain than to the torso core belong to the arm.
        d_arm = np.minimum(seg_dist(p, sh, EL_L if s > 0 else EL_R), seg_dist(p, EL_L if s > 0 else EL_R, WR_L if s > 0 else WR_R))
        d_torso = seg_dist(p, JPOS["hips"], JPOS["neck"]) - 0.1
        g[arm & (d_arm < d_torso)] = f"arm_{side}"
    return g

# ============================================================================ facial morph targets (ARKit names)

MORPHS = ["jawOpen", "mouthFunnel", "mouthPucker", "mouthSmileLeft", "mouthSmileRight", "mouthStretchLeft",
          "mouthStretchRight", "eyeBlinkLeft", "eyeBlinkRight", "browInnerUp"]
JAW_PIVOT = np.array([0, 1.625, -0.005])
JAW_ANGLE = math.radians(11)

def smooth(x):
    x = np.clip(x, 0, 1)
    return x * x * (3 - 2 * x)

def gauss(p, c, r):
    return np.exp(-np.sum(((p - c) / r) ** 2, axis=1))

def rot_x(p, pivot, ang):
    q = p - pivot
    c, s = math.cos(ang), math.sin(ang)
    return np.stack([q[:, 0], q[:, 1] * c - q[:, 2] * s, q[:, 1] * s + q[:, 2] * c], axis=1) + pivot

def jaw_weight(p, kind):
    if kind == "jaw":
        return np.ones(len(p))
    if kind != "face":
        return np.zeros(len(p))
    below = smooth((Y_LIP - p[:, 1]) / 0.004 + 0.5)                 # sharp at the lip parting
    corner = smooth((0.040 - np.abs(p[:, 0])) / 0.02)               # fades past the mouth corners
    front = smooth((p[:, 2] - 0.0) / 0.05)                          # the jaw, not the neck behind it
    neck = smooth((p[:, 1] - 1.515) / 0.03)
    lower = below * np.maximum(corner, smooth((Y_LIP - 0.012 - p[:, 1]) / 0.01))
    return lower * front * neck

def morph_deltas(p, kind, eye=None):
    """kind: face (head surface), jaw (lower teeth/tongue), upper (upper teeth), lidL/lidR, inner, none."""
    out = {m: np.zeros_like(p) for m in MORPHS}
    if kind == "none":
        return out
    wj = jaw_weight(p, kind)
    out["jawOpen"] = (rot_x(p, JAW_PIVOT, JAW_ANGLE) - p) * wj[:, None]
    if kind in ("face", "inner"):
        lips = gauss(p, np.array([0, Y_LIP, Z_LIP]), np.array([0.030, 0.014, 0.020])) * (kind == "face")
        upper = (p[:, 1] > Y_LIP).astype(float)
        f = np.zeros_like(p)
        f[:, 2] = 0.0065 * lips
        f[:, 0] = -0.30 * p[:, 0] * lips
        f[:, 1] = 0.0022 * lips * (2 * upper - 1)
        out["mouthFunnel"] = f
        pk = np.zeros_like(p)
        pk[:, 2] = 0.0075 * lips
        pk[:, 0] = -0.38 * p[:, 0] * lips
        out["mouthPucker"] = pk
        for s, side in ((1, "Left"), (-1, "Right")):
            corner = np.array([0.024 * s, Y_LIP, 0.092])
            wc = gauss(p, corner, np.array([0.016, 0.012, 0.022])) * (kind == "face")
            cheek = gauss(p, np.array([0.036 * s, 1.618, 0.078]), np.array([0.02, 0.016, 0.02])) * (kind == "face")
            sm = np.zeros_like(p)
            sm[:, 0] = 0.0035 * s * wc
            sm[:, 1] = 0.0050 * wc + 0.0022 * cheek
            sm[:, 2] = -0.0030 * wc + 0.0010 * cheek
            out[f"mouthSmile{side}"] = sm
            st = np.zeros_like(p)
            st[:, 0] = 0.0055 * s * wc
            st[:, 1] = -0.0010 * wc
            out[f"mouthStretch{side}"] = st
        brow = gauss(p, np.array([0, 1.684, 0.088]), np.array([0.024, 0.010, 0.02])) * (kind == "face")
        out["browInnerUp"] = np.stack([np.zeros(len(p)), 0.0042 * brow, np.zeros(len(p))], axis=1)
    if kind in ("lidL", "lidR"):
        name = "eyeBlinkLeft" if kind == "lidL" else "eyeBlinkRight"
        out[name] = rot_x(p, eye, math.radians(62)) - p
    return out

# ============================================================================ animation

X, Y, Z = (1.0, 0.0, 0.0), (0.0, 1.0, 0.0), (0.0, 0.0, 1.0)

def arm_axes(side):
    """A-pose bone direction and the elbow hinge (flexing by +angle swings the forearm forward, +Z)."""
    s = 1.0 if side == "L" else -1.0
    d = ARM_DIR * np.array([s, 1, 1])
    hinge = np.cross(d, Z)
    return tuple(d), tuple(hinge / np.linalg.norm(hinge))

def seq(*steps):
    """Rotations applied in order: [(axis, degrees), ...] -> quaternion (x, y, z, w)."""
    q = (0.0, 0.0, 0.0, 1.0)
    for axis, deg in steps:
        q = quat_mul(quat_axis(axis, math.radians(deg)), q)
    return q

def pose_at(t, duration):
    """Local joint rotations (quaternions, parent axes) + hips translation: a seated talker."""
    def env(a, b, ramp=0.5):
        return float(smooth(np.array((t - a) / ramp)) * smooth(np.array((b - t) / ramp)))
    breath = math.sin(2 * math.pi * t / 4.2)
    sway = math.sin(2 * math.pi * t / 7.3)
    g1 = env(1.6, 4.4)          # right hand: open-palm "explaining" gesture
    g2 = env(6.0, 8.6)          # both hands lift: "honestly..."
    g3 = env(9.6, 11.8)         # left hand to the chest
    beat = math.sin(2 * math.pi * t * 1.7)
    r = {}
    r["hips"] = seq((X, -9 + 0.6 * sway), (Y, 1.5 * sway))
    r["spine"] = seq((X, 5 + 0.6 * breath), (Y, -0.8 * sway), (Z, 0.5 * sway))
    r["chest"] = seq((X, 7 + 1.0 * breath + 2.5 * g2), (Y, -1.2 * sway))
    r["neck"] = seq((X, 4 - 1.0 * g2), (Y, 1.0 * sway))
    r["head"] = seq((X, -4.0 + 1.0 * math.sin(2 * math.pi * t / 5.1)), (Y, 3.0 * math.sin(2 * math.pi * t / 9.0)),
                    (Z, 1.2 * sway))
    sac = math.floor(t / 1.7)
    ex, ey = 2.0 * math.sin(sac * 12.9898) - 1.0, 3.0 * math.sin(sac * 78.233)
    r["eye_L"] = r["eye_R"] = seq((X, ex), (Y, ey))
    for s, side in ((1, "L"), (-1, "R")):
        d, hinge = arm_axes(side)
        r[f"upperleg_{side}"] = seq((X, -80), (Z, 7 * s))
        r[f"lowerleg_{side}"] = seq((X, 86), (Z, -3 * s))
        r[f"foot_{side}"] = seq((X, 4))
        r[f"clavicle_{side}"] = seq((Z, s * (-3 + 3.0 * g2)))
        # Rest: upper arm hanging at the side, forearm forward onto the armrest.
        lower, fwd, out = -38.0, -16.0, 0.0
        flex, pron, wrist, wtwist = 72.0, 25.0, 8.0, 0.0
        k = g1 if side == "R" else g3
        if side == "R":
            fwd += -20 * k
            lower += 6 * k
            flex += 40 * k + 6 * beat * k
            pron += -95 * k
            wrist += -25 * k
        else:
            fwd += -14 * k
            out += -20 * k
            flex += 42 * k
            pron += 30 * k
            wrist += 10 * k
        fwd += -14 * g2
        lower += 8 * g2
        flex += 30 * g2 + 5 * beat * g2
        pron += -70 * g2
        r[f"upperarm_{side}"] = seq((Z, lower * s), (X, fwd), (Y, out * s))
        r[f"lowerarm_{side}"] = seq((d, pron * s), (hinge, flex))
        r[f"hand_{side}"] = seq((hinge, wrist), (d, wtwist))
    hips_t = (0.0, 0.553 + 0.002 * breath, -0.045)
    return r, hips_t

# ============================================================================ build

MATERIALS = {  # base color (linear), roughness
    "skin": ((0.30, 0.165, 0.105), 0.50), "lips": ((0.24, 0.085, 0.072), 0.40), "hair": ((0.016, 0.012, 0.010), 0.55),
    "brow": ((0.018, 0.013, 0.010), 0.95), "shirt": ((0.115, 0.022, 0.030), 0.85), "pants": ((0.028, 0.040, 0.075), 0.78),
    "shoe": ((0.62, 0.60, 0.57), 0.5), "sole": ((0.08, 0.075, 0.07), 0.7), "sclera": ((0.78, 0.74, 0.70), 0.12),
    "iris": ((0.07, 0.035, 0.018), 0.10), "pupil": ((0.004, 0.003, 0.003), 0.05), "teeth": ((0.72, 0.68, 0.58), 0.28),
    "mouth": ((0.035, 0.008, 0.009), 0.7), "tongue": ((0.20, 0.05, 0.05), 0.45),
}

def build(path, duration, verbose=True):
    pieces = []  # (tag, verts, normals, tris, weight group, morph kind, eye)

    def log(msg):
        if verbose:
            print(msg, flush=True)

    head = head_part()
    hv, ht = surface_nets(head, (-0.10, 1.43, -0.125), (0.10, 1.785, 0.14), 0.002)
    hv, hn, ht, htags = finish(head, hv, ht, 0.002)
    cen = (hv[ht[:, 0]] + hv[ht[:, 1]] + hv[ht[:, 2]]) / 3
    fnrm = hn[ht[:, 0]] + hn[ht[:, 1]] + hn[ht[:, 2]]
    inside = (np.abs(sd_ellipsoid(cen, MOUTH_BAG, MOUTH_BAG_R)) < 0.0035) & (((MOUTH_BAG - cen) * fnrm).sum(axis=1) > 0)
    htags = np.where(inside, "mouth", htags)
    log(f"head: {len(hv)} verts, {len(ht)} tris ({inside.sum()} in the mouth)")
    for tag in ("skin", "lips", "mouth"):
        pieces.append((tag, hv, hn, ht[htags == tag], "head", "face", None))
    hp = hair_part()
    v, t = surface_nets(hp, (-0.10, 1.55, -0.13), (0.10, 1.80, 0.12), 0.002)
    v, n, t, _ = finish(hp, v, t, 0.002)
    log(f"hair: {len(v)} verts, {len(t)} tris")
    pieces.append(("hair", v, n, t, "head", "none", None))
    bp = brow_part()
    v, t = surface_nets(bp, (-0.055, 1.676, 0.066), (0.055, 1.700, 0.098), 0.0012)
    v, n, t, _ = finish(bp, v, t, 0.0012)
    pieces.append(("brow", v, n, t, "head", "face", None))

    for side in ("L", "R"):
        hp = hand_part(side)
        wr, he = (WR_L, HE_L) if side == "L" else (WR_R, HE_R)
        lo = np.minimum(wr, he) - 0.11
        hi = np.maximum(wr, he) + 0.11
        v, t = surface_nets(hp, lo, hi, 0.003)
        v, n, t, _ = finish(hp, v, t, 0.003)
        log(f"hand {side}: {len(v)} verts, {len(t)} tris")
        pieces.append(("skin", v, n, t, f"hand_{side}", "none", None))

    body = body_part()
    bv, bt = surface_nets(body, (-0.62, -0.02, -0.17), (0.62, 1.52, 0.25), 0.0065)
    bv, bn, bt, btags = finish(body, bv, bt, 0.0065)
    log(f"body: {len(bv)} verts, {len(bt)} tris")
    for tag in ("shirt", "pants", "shoe", "sole"):
        pieces.append((tag, bv, bn, bt[btags == tag], "body", "none", None))

    for i, c in enumerate(EYES):
        v, n, t = uv_sphere(c, EYE_R)
        ang = np.degrees(np.arccos(np.clip(n[:, 2], -1, 1)))
        # Bulge the cornea a little.
        v = v + n * (0.0009 * smooth(np.array((24 - ang) / 10)))[:, None]
        face_ang = np.degrees(np.arccos(np.clip(((v[t[:, 0]] + v[t[:, 1]] + v[t[:, 2]]) / 3 - c) @ [0, 0, 1] / EYE_R, -1, 1)))
        eye = "eye_L" if i == 0 else "eye_R"
        pieces.append(("pupil", v, n, t[face_ang < 7.5], eye, "none", None))
        pieces.append(("iris", v, n, t[(face_ang >= 7.5) & (face_ang < 21)], eye, "none", None))
        pieces.append(("sclera", v, n, t[face_ang >= 21], eye, "none", None))
        lv, ln, lt = shell(c, EYE_R + 0.0016, math.radians(4), math.radians(70), math.radians(-80), math.radians(80))
        pieces.append(("skin", lv, ln, lt, "head", "lidL" if i == 0 else "lidR", c))
        lv, ln, lt = shell(c, EYE_R + 0.0012, math.radians(114), math.radians(165), math.radians(-80), math.radians(80), 6)
        pieces.append(("skin", lv, ln, lt, "head", "none", None))

    # Teeth arcs just inside the slot; the tongue on the bag floor.
    tv, tn, tt = arc_band(Y_LIP + 0.0010, Y_LIP + 0.0085, 0.0905, 0.026, math.radians(34))
    pieces.append(("teeth", tv, tn, tt, "head", "upper", None))
    tv, tn, tt = arc_band(Y_LIP - 0.0085, Y_LIP - 0.0012, 0.0885, 0.024, math.radians(33))
    pieces.append(("teeth", tv, tn, tt, "head", "jaw", None))
    gv, gn, gt = uv_sphere(np.array([0, Y_LIP - 0.0125, 0.070]), 1.0, 12, 20)
    gv = (gv - [0, Y_LIP - 0.0125, 0.070]) * [0.017, 0.006, 0.020] + [0, Y_LIP - 0.0125, 0.070]
    gn = gn / [0.017, 0.006, 0.020]
    gn /= np.linalg.norm(gn, axis=1, keepdims=True)
    pieces.append(("tongue", gv, gn, gt, "head", "jaw", None))

    # ------------------------------------------------------------------ glTF
    g = GltfBuilder("CleverFX gen_rigged_character (procedural SDF humanoid)")
    mats = {name: g.material(name, col, rough) for name, (col, rough) in MATERIALS.items()}
    primitives = []
    total_v = total_t = 0
    body_group_cache = {}
    for tag, verts, nrms, tris, group, kind, eye in pieces:
        if len(tris) == 0:
            continue
        used = np.unique(tris)
        remap = -np.ones(len(verts), np.int64)
        remap[used] = np.arange(len(used))
        v, n, t = verts[used], nrms[used], remap[tris]
        if group == "body":
            key = id(verts)
            if key not in body_group_cache:
                body_group_cache[key] = body_groups(verts)
            groups = body_group_cache[key][used]
            joints = np.zeros((len(v), 4), int)
            weights = np.zeros((len(v), 4))
            for gname in np.unique(groups):
                m = groups == gname
                joints[m], weights[m] = weights_for(v[m], gname)
        elif group in ("eye_L", "eye_R"):
            joints = np.zeros((len(v), 4), int)
            joints[:, 0] = JI[group]
            weights = np.zeros((len(v), 4))
            weights[:, 0] = 1
        elif group == "head":
            hw = smooth((v[:, 1] - 1.515) / 0.04)            # fully head from the jaw line up
            cw = smooth((1.47 - v[:, 1]) / 0.04) * (1 - hw)    # neck base blends into the chest
            joints = np.zeros((len(v), 4), int)
            joints[:, :3] = [JI["head"], JI["neck"], JI["chest"]]
            weights = np.zeros((len(v), 4))
            weights[:, 0], weights[:, 2] = hw, cw
            weights[:, 1] = 1 - hw - cw
        else:
            joints, weights = weights_for(v, group)
        mk = "inner" if kind == "inner_cavity" else kind
        deltas = morph_deltas(v, mk, eye)
        if kind == "inner_cavity":   # the cavity floor follows the jaw so the opening never shows a gap
            low = smooth((Y_LIP - 0.004 - v[:, 1]) / 0.012)
            deltas["jawOpen"] = (rot_x(v, JAW_PIVOT, JAW_ANGLE) - v) * low[:, None]
        ndeltas = {m: np.zeros_like(n) for m in MORPHS}
        jw = {"face": lambda: jaw_weight(v, "face"), "jaw": lambda: np.ones(len(v)),
              "inner_cavity": lambda: smooth((Y_LIP - 0.004 - v[:, 1]) / 0.012)}.get(kind)
        if jw is not None:
            ndeltas["jawOpen"] = (rot_x(n, np.zeros(3), JAW_ANGLE) - n) * jw()[:, None]
        if kind in ("lidL", "lidR"):
            ndeltas["eyeBlinkLeft" if kind == "lidL" else "eyeBlinkRight"] = rot_x(n, np.zeros(3), math.radians(62)) - n
        targets = []
        for name in MORPHS:
            target = {}
            for attr, d in (("POSITION", deltas[name]), ("NORMAL", ndeltas[name])):
                nz = np.nonzero(np.abs(d).max(axis=1) > 1e-7)[0]
                acc = {"count": len(v), "componentType": 5126, "type": "VEC3"}
                if len(nz):   # sparse: only the moved vertices are stored (a zero target has no data)
                    idx = g._view(nz.astype("<u4").tobytes())
                    val = g._view(d[nz].astype("<f4").tobytes())
                    acc["sparse"] = {"count": int(len(nz)), "indices": {"bufferView": idx, "componentType": UINT},
                                     "values": {"bufferView": val}}
                if attr == "POSITION":   # required for POSITION targets: bounds of the full (densified) data
                    lo, hi = d.min(axis=0), d.max(axis=0)
                    acc["min"] = [float(x) for x in lo]
                    acc["max"] = [float(x) for x in hi]
                g.doc["accessors"].append(acc)
                target[attr] = len(g.doc["accessors"]) - 1
            targets.append(target)
        weights = weights / weights.sum(axis=1, keepdims=True)
        joints = np.where(weights > 0, joints, 0)   # zero-weight influences reference joint 0
        attrs = {
            "POSITION": g.accessor([tuple(map(float, x)) for x in v], "VEC3", target=ARRAY_BUFFER, bounds=True),
            "NORMAL": g.accessor([tuple(map(float, x)) for x in n], "VEC3", target=ARRAY_BUFFER),
            "JOINTS_0": g.accessor([tuple(int(j) for j in x) for x in joints], "VEC4", UBYTE, target=ARRAY_BUFFER),
            "WEIGHTS_0": g.accessor([tuple(map(float, x)) for x in weights], "VEC4", target=ARRAY_BUFFER),
        }
        index = g.accessor([int(i) for i in t.ravel()], "SCALAR", UINT, target=ELEMENT_ARRAY_BUFFER)
        primitives.append({"attributes": attrs, "indices": index, "material": mats[tag], "targets": targets})
        total_v += len(v)
        total_t += len(t)
    g.doc["meshes"].append({"name": "character", "primitives": primitives, "weights": [0.0] * len(MORPHS),
                            "extras": {"targetNames": MORPHS}})

    # Skeleton nodes (joint order = node order 0..N-1), then the skinned mesh node.
    for name, parent, pos in JOINTS:
        local = JPOS[name] - (JPOS[parent] if parent else 0)
        g.node(name, translation=[float(x) for x in local])
    for name, parent, _ in JOINTS:
        if parent:
            g.doc["nodes"][JI[parent]].setdefault("children", []).append(JI[name])
    ibm = g.accessor([(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, *(-JPOS[n]).tolist(), 1) for n, _, _ in JOINTS], "MAT4")
    g.doc["skins"] = [{"name": "character_skin", "joints": list(range(len(JOINTS))), "inverseBindMatrices": ibm,
                       "skeleton": JI["root"]}]
    mesh_node = g.node("character", mesh=0, skin=0)
    g.doc["scenes"][0]["nodes"] = [JI["root"], mesh_node]

    # Animation: sampled at 15 fps, LINEAR (slerp for rotations).
    fps = 15
    frames = int(round(duration * fps)) + 1
    times = [i / fps for i in range(frames)]
    t_acc = g.accessor(times, "SCALAR", bounds=True)
    samplers, channels = [], []
    poses = [pose_at(t, duration) for t in times]
    for name in [n for n, _, _ in JOINTS if n != "root"]:
        if name not in poses[0][0]:
            continue
        rows = []
        prev = None
        for rot, _ in poses:
            q = rot[name]
            if prev is not None and sum(a * b for a, b in zip(prev, q)) < 0:
                q = tuple(-c for c in q)
            rows.append(q)
            prev = q
        samplers.append({"input": t_acc, "output": g.accessor(rows, "VEC4"), "interpolation": "LINEAR"})
        channels.append({"sampler": len(samplers) - 1, "target": {"node": JI[name], "path": "rotation"}})
    samplers.append({"input": t_acc, "output": g.accessor([p[1] for p in poses], "VEC3"), "interpolation": "LINEAR"})
    channels.append({"sampler": len(samplers) - 1, "target": {"node": JI["hips"], "path": "translation"}})
    g.doc["animations"] = [{"name": "idle_talk", "samplers": samplers, "channels": channels}]
    size = g.write(path)
    log(f"wrote {path}: {total_v} verts, {total_t} tris, {len(primitives)} primitives, {len(JOINTS)} joints, "
        f"{len(MORPHS)} morph targets, {duration:.1f} s clip, {size / 1e6:.1f} MB")


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("out", type=Path)
    ap.add_argument("--duration", type=float, default=18.0)
    a = ap.parse_args()
    a.out.parent.mkdir(parents=True, exist_ok=True)
    build(a.out, a.duration)
