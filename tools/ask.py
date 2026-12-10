"""cleverfx ask: a geometric, framing, ray and contact oracle over CleverFX scene IR.

Answers questions about a scene before it is rendered, without the GPU:

  bounds <object>              world-space AABB, center and dimensions
  screen <object>              projected pixel box [x0, y0, x1, y1], coverage % and inside_fraction
  ray <ox,oy,oz> <dx,dy,dz>    nearest hit: point, distance, normal and object
  contact <objA> <objB>        signed surface gap in meters (negative = penetration depth)
  auto_frame <object> [fill]   camera pos/target that frames the object at a target fill (default 0.6)
  objects                      the selectable objects
  plugin [query]               what the scene's OraclePlugins baked: one answer, or every fact and finding

Objects are selected by source index (`3` or `#3`), `kind#n` (`mesh#0`, `rbox#2`), IR line
(`line:14`), an IR trailing comment `# name: hero` (`hero`), a material name (`m0`, every
object using it), or `all`. Analytic primitives are exact; meshes use their triangles.
"""

import argparse
import json
import math
from pathlib import Path
import shlex
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lint import ALLOWED, PRIMITIVES, fields, rotation  # noqa: E402
from mesh_assets import split_assets  # noqa: E402
from plugin_discover import answer_query, plugin_records  # noqa: E402
from scene_input import asset_directory, read_scene  # noqa: E402


EPS = 1e-9
CONTACT_TOL = 1e-3  # |gap| within 1 mm counts as touching


# ------------------------------------------------------------------ vector math

def add(a, b): return (a[0] + b[0], a[1] + b[1], a[2] + b[2])
def sub(a, b): return (a[0] - b[0], a[1] - b[1], a[2] - b[2])
def mul(a, s): return (a[0] * s, a[1] * s, a[2] * s)
def dot(a, b): return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]
def cross(a, b): return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])
def length(a): return math.sqrt(dot(a, a))


def norm(a):
    n = length(a)
    return mul(a, 1.0 / n) if n > 0 else (0.0, 0.0, 0.0)


def matvec(cols, v):
    """cols: three column vectors."""
    return (cols[0][0] * v[0] + cols[1][0] * v[1] + cols[2][0] * v[2],
            cols[0][1] * v[0] + cols[1][1] * v[1] + cols[2][1] * v[2],
            cols[0][2] * v[0] + cols[1][2] * v[1] + cols[2][2] * v[2])


def rnd(v, digits=5):
    if isinstance(v, (list, tuple)):
        return [rnd(x, digits) for x in v]
    return round(v, digits) if isinstance(v, float) else v


# ------------------------------------------------------------------ shapes

class Shape:
    """World-space geometry: aabb, signed distance, ray hit and surface samples."""

    def aabb(self):
        raise NotImplementedError

    def sdf(self, p):
        raise NotImplementedError

    def grad(self, p):
        h = 1e-5
        return norm((self.sdf((p[0] + h, p[1], p[2])) - self.sdf((p[0] - h, p[1], p[2])),
                     self.sdf((p[0], p[1] + h, p[2])) - self.sdf((p[0], p[1] - h, p[2])),
                     self.sdf((p[0], p[1], p[2] + h)) - self.sdf((p[0], p[1], p[2] - h))))

    def closest(self, p):
        """Closest surface point (exact for the exact SDFs used here)."""
        q = p
        for _ in range(4):
            d = self.sdf(q)
            if abs(d) < 1e-9:
                break
            q = sub(q, mul(self.grad(q), d))
        return q

    def intersect(self, o, d, tmax):
        """Sphere-trace the SDF inside the AABB slab interval. Returns (t, normal) or None."""
        span = slab(self.aabb(), o, d)
        if span is None:
            return None
        t0, t1 = max(span[0], 0.0), min(span[1], tmax)
        if t0 > t1:
            return None
        t = t0
        p = add(o, mul(d, t))
        inside = self.sdf(p) < 0
        for _ in range(512):
            p = add(o, mul(d, t))
            dist = self.sdf(p)
            if abs(dist) < 1e-7:
                return t, self.normal_toward(p, d)
            step = abs(dist)
            t += max(step, 1e-7)
            if t > t1 + 1e-6:
                return None
            if (dist < 0) != inside:  # crossed: bisect
                lo, hi = t - step, t
                for _ in range(60):
                    mid = 0.5 * (lo + hi)
                    if (self.sdf(add(o, mul(d, mid))) < 0) == inside:
                        lo = mid
                    else:
                        hi = mid
                return hi, self.normal_toward(add(o, mul(d, hi)), d)
        return None

    def normal_toward(self, p, d):
        n = self.grad(p)
        return n if dot(n, d) <= 0 else mul(n, -1.0)

    def samples(self):
        raise NotImplementedError


def slab(box, o, d):
    lo, hi = box
    t0, t1 = -math.inf, math.inf
    for i in range(3):
        if abs(d[i]) < 1e-15:
            if o[i] < lo[i] or o[i] > hi[i]:
                return None
            continue
        a, b = (lo[i] - o[i]) / d[i], (hi[i] - o[i]) / d[i]
        if a > b:
            a, b = b, a
        t0, t1 = max(t0, a), min(t1, b)
        if t0 > t1:
            return None
    return t0, t1


def box_sdf(q, half):
    d = (abs(q[0]) - half[0], abs(q[1]) - half[1], abs(q[2]) - half[2])
    outside = math.sqrt(max(d[0], 0) ** 2 + max(d[1], 0) ** 2 + max(d[2], 0) ** 2)
    return outside + min(max(d), 0.0)


def grid(n):
    return [(i + 0.5) / n for i in range(n)]


class Sphere(Shape):
    def __init__(self, c, r):
        self.c, self.r = c, r

    def aabb(self):
        return sub(self.c, (self.r,) * 3), add(self.c, (self.r,) * 3)

    def sdf(self, p):
        return length(sub(p, self.c)) - self.r

    def grad(self, p):
        return norm(sub(p, self.c))

    def intersect(self, o, d, tmax):
        oc = sub(o, self.c)
        a = dot(d, d)
        b = dot(oc, d)
        disc = b * b - a * (dot(oc, oc) - self.r * self.r)
        if disc < 0:
            return None
        s = math.sqrt(disc)
        for t in ((-b - s) / a, (-b + s) / a):
            if 0 <= t <= tmax:
                return t, self.normal_toward(add(o, mul(d, t)), d)
        return None

    def samples(self):
        out = []
        n = 48
        for i in range(n // 2 + 1):
            th = math.pi * i / (n // 2)
            for j in range(n):
                ph = 2 * math.pi * j / n
                out.append(add(self.c, mul((math.sin(th) * math.cos(ph), math.sin(th) * math.sin(ph), math.cos(th)),
                                           self.r)))
        return out


class Box(Shape):
    """Axis-aligned rounded box (r = 0 for a sharp box)."""

    def __init__(self, c, half, r=0.0, flip=False):
        self.c, self.half, self.r, self.flip = c, half, min(r, min(half)), flip

    def aabb(self):
        return sub(self.c, self.half), add(self.c, self.half)

    def sdf(self, p):
        q = sub(p, self.c)
        inner = tuple(h - self.r for h in self.half)
        d = box_sdf(q, inner) - self.r
        return d

    def intersect(self, o, d, tmax):
        if self.r > 0:
            return Shape.intersect(self, o, d, tmax)
        span = slab(self.aabb(), o, d)
        if span is None:
            return None
        for t in span:
            if 0 <= t <= tmax:
                p = add(o, mul(d, t))
                return t, self.normal_toward(p, d)
        return None

    def grad(self, p):
        if self.r > 0:
            return Shape.grad(self, p)
        q = sub(p, self.c)
        rel = [abs(q[i]) / self.half[i] if self.half[i] > 0 else 0 for i in range(3)]
        axis = rel.index(max(rel))
        n = [0.0, 0.0, 0.0]
        n[axis] = 1.0 if q[axis] >= 0 else -1.0
        return tuple(n)

    def surface(self, raw):
        inner = tuple(max(h - self.r, 0.0) for h in self.half)
        clamped = tuple(max(-i, min(i, v)) for i, v in zip(inner, raw))
        diff = sub(raw, clamped)
        dl = length(diff)
        if self.r > 0 and dl > 1e-9:
            return add(self.c, add(clamped, mul(diff, self.r / dl)))
        return add(self.c, raw)

    def samples(self):
        # area-uniform grid on the six faces, about 3000 points in all
        h = self.half
        area = 8 * (h[0] * h[1] + h[1] * h[2] + h[0] * h[2])
        spacing = math.sqrt(max(area, 1e-12) / 3000.0)
        out = []
        for ax in range(3):
            a1, a2 = (ax + 1) % 3, (ax + 2) % 3
            n1 = max(2, min(200, int(math.ceil(2 * h[a1] / spacing))))
            n2 = max(2, min(200, int(math.ceil(2 * h[a2] / spacing))))
            for sgn in (-1.0, 1.0):
                for i in range(n1 + 1):
                    for j in range(n2 + 1):
                        raw = [0.0, 0.0, 0.0]
                        raw[ax] = sgn * h[ax]
                        raw[a1] = (2 * i / n1 - 1) * h[a1]
                        raw[a2] = (2 * j / n2 - 1) * h[a2]
                        out.append(self.surface(tuple(raw)))
        return out


class Cylinder(Shape):
    def __init__(self, a, b, r):
        self.a, self.b, self.r = a, b, r
        self.center = mul(add(a, b), 0.5)
        axis = sub(b, a)
        self.len = length(axis) * 0.5
        self.axis = norm(axis)

    def aabb(self):
        ext = tuple(self.r * math.sqrt(max(0.0, 1 - n * n)) for n in self.axis)
        lo = tuple(min(x, y) - e for x, y, e in zip(self.a, self.b, ext))
        hi = tuple(max(x, y) + e for x, y, e in zip(self.a, self.b, ext))
        return lo, hi

    def sdf(self, p):
        q = sub(p, self.center)
        axial = dot(q, self.axis)
        radial = length(sub(q, mul(self.axis, axial)))
        r, z = radial - self.r, abs(axial) - self.len
        return math.hypot(max(r, 0), max(z, 0)) + min(max(r, z), 0)

    def samples(self):
        tmp = (0, 0, 1) if abs(self.axis[2]) < 0.9 else (1, 0, 0)
        u = norm(cross(tmp, self.axis))
        v = cross(self.axis, u)
        out = []
        n = 48
        for i in range(n):
            ph = 2 * math.pi * i / n
            ring = add(mul(u, math.cos(ph)), mul(v, math.sin(ph)))
            for k in range(13):
                s = k / 12
                out.append(add(add(self.a, mul(sub(self.b, self.a), s)), mul(ring, self.r)))
            for k in range(1, 6):
                for end in (self.a, self.b):
                    out.append(add(end, mul(ring, self.r * k / 6)))
        out += [self.a, self.b]
        return out


class Torus(Shape):
    def __init__(self, c, axis, major, minor):
        self.c, self.axis, self.major, self.minor = c, axis, major, minor

    def aabb(self):
        half = tuple(self.minor if i == self.axis else self.major + self.minor for i in range(3))
        return sub(self.c, half), add(self.c, half)

    def sdf(self, p):
        q = sub(p, self.c)
        radial = math.hypot(*(q[i] for i in range(3) if i != self.axis))
        return math.hypot(radial - self.major, q[self.axis]) - self.minor

    def samples(self):
        out = []
        others = [i for i in range(3) if i != self.axis]
        for iu in range(48):
            u = 2 * math.pi * iu / 48
            for iv in range(16):
                v = 2 * math.pi * iv / 16
                rr = self.major + self.minor * math.cos(v)
                p = [0.0, 0.0, 0.0]
                p[others[0]] = rr * math.cos(u)
                p[others[1]] = rr * math.sin(u)
                p[self.axis] = self.minor * math.sin(v)
                out.append(add(self.c, tuple(p)))
        return out


class Rect(Shape):
    """Two-sided quad c ± u ± v (u, v are half sides)."""

    def __init__(self, c, u, v):
        self.c, self.u, self.v = c, u, v
        self.n = norm(cross(u, v))

    def corners(self):
        c, u, v = self.c, self.u, self.v
        return [sub(sub(c, u), v), sub(add(c, u), v), add(add(c, u), v), add(sub(c, u), v)]

    def aabb(self):
        pts = self.corners()
        return tuple(min(p[i] for p in pts) for i in range(3)), tuple(max(p[i] for p in pts) for i in range(3))

    def local(self, p):
        q = sub(p, self.c)
        uu, vv = dot(self.u, self.u), dot(self.v, self.v)
        return dot(q, self.u) / uu if uu else 0, dot(q, self.v) / vv if vv else 0

    def closest(self, p):
        s, t = self.local(p)
        s, t = max(-1, min(1, s)), max(-1, min(1, t))
        return add(self.c, add(mul(self.u, s), mul(self.v, t)))

    def sdf(self, p):
        return length(sub(p, self.closest(p)))  # unsigned: a rect has no inside

    def intersect(self, o, d, tmax):
        denom = dot(d, self.n)
        if abs(denom) < 1e-15:
            return None
        t = dot(sub(self.c, o), self.n) / denom
        if not 0 <= t <= tmax:
            return None
        s, w = self.local(add(o, mul(d, t)))
        if abs(s) > 1 or abs(w) > 1:
            return None
        return t, self.n if denom < 0 else mul(self.n, -1.0)

    def samples(self):
        return [add(self.c, add(mul(self.u, 2 * a - 1), mul(self.v, 2 * b - 1)))
                for a in [0.0] + grid(24) + [1.0] for b in [0.0] + grid(24) + [1.0]]


class Mesh(Shape):
    """World-space triangle mesh with a median-split BVH."""

    LEAF = 8

    def __init__(self, verts, tris):
        self.verts, self.tris = verts, tris
        self.nodes = []
        if tris:
            order = list(range(len(tris)))
            cents = [mul(add(add(verts[a], verts[b]), verts[c]), 1 / 3) for a, b, c in tris]
            self.order = order
            self.build(order, cents, 0, len(order))

    def tri_box(self, i):
        a, b, c = (self.verts[k] for k in self.tris[i])
        return (tuple(min(a[j], b[j], c[j]) for j in range(3)), tuple(max(a[j], b[j], c[j]) for j in range(3)))

    def build(self, order, cents, start, end):
        lo, hi = [math.inf] * 3, [-math.inf] * 3
        for k in range(start, end):
            blo, bhi = self.tri_box(order[k])
            for j in range(3):
                lo[j] = min(lo[j], blo[j])
                hi[j] = max(hi[j], bhi[j])
        index = len(self.nodes)
        self.nodes.append([tuple(lo), tuple(hi), start, end, -1, -1])
        if end - start > self.LEAF:
            ext = [hi[j] - lo[j] for j in range(3)]
            axis = ext.index(max(ext))
            part = sorted(order[start:end], key=lambda i: cents[i][axis])
            order[start:end] = part
            mid = (start + end) // 2
            left = self.build(order, cents, start, mid)
            right = self.build(order, cents, mid, end)
            self.nodes[index][4], self.nodes[index][5] = left, right
        return index

    def aabb(self):
        return self.nodes[0][0], self.nodes[0][1]

    def intersect(self, o, d, tmax):
        best = None
        inv = tuple(1.0 / x if abs(x) > 1e-15 else math.copysign(1e15, x if x else 1.0) for x in d)
        stack = [0] if self.nodes else []
        while stack:
            lo, hi, start, end, left, right = self.nodes[stack.pop()]
            t0, t1 = 0.0, best[0] if best else tmax
            hit = True
            for j in range(3):
                a, b = (lo[j] - o[j]) * inv[j], (hi[j] - o[j]) * inv[j]
                if a > b:
                    a, b = b, a
                t0, t1 = max(t0, a), min(t1, b)
                if t0 > t1:
                    hit = False
                    break
            if not hit:
                continue
            if left < 0:
                for k in range(start, end):
                    r = self.hit_tri(self.order[k], o, d)
                    if r and r[0] <= (best[0] if best else tmax):
                        best = r
            else:
                stack += [left, right]
        if not best:
            return None
        t, n = best
        return t, n if dot(n, d) <= 0 else mul(n, -1.0)

    def hit_tri(self, i, o, d):
        a, b, c = (self.verts[k] for k in self.tris[i])
        e1, e2 = sub(b, a), sub(c, a)
        pv = cross(d, e2)
        det = dot(e1, pv)
        if abs(det) < 1e-18:
            return None
        inv = 1.0 / det
        tv = sub(o, a)
        u = dot(tv, pv) * inv
        if u < -1e-12 or u > 1 + 1e-12:
            return None
        qv = cross(tv, e1)
        v = dot(d, qv) * inv
        if v < -1e-12 or u + v > 1 + 1e-12:
            return None
        t = dot(e2, qv) * inv
        return (t, norm(cross(e1, e2))) if t >= 0 else None

    @staticmethod
    def closest_on_tri(p, a, b, c):
        ab, ac, ap = sub(b, a), sub(c, a), sub(p, a)
        d1, d2 = dot(ab, ap), dot(ac, ap)
        if d1 <= 0 and d2 <= 0:
            return a
        bp = sub(p, b)
        d3, d4 = dot(ab, bp), dot(ac, bp)
        if d3 >= 0 and d4 <= d3:
            return b
        vc = d1 * d4 - d3 * d2
        if vc <= 0 and d1 >= 0 and d3 <= 0:
            return add(a, mul(ab, d1 / (d1 - d3)))
        cp = sub(p, c)
        d5, d6 = dot(ab, cp), dot(ac, cp)
        if d6 >= 0 and d5 <= d6:
            return c
        vb = d5 * d2 - d1 * d6
        if vb <= 0 and d2 >= 0 and d6 <= 0:
            return add(a, mul(ac, d2 / (d2 - d6)))
        va = d3 * d6 - d5 * d4
        if va <= 0 and (d4 - d3) >= 0 and (d5 - d6) >= 0:
            return add(b, mul(sub(c, b), (d4 - d3) / ((d4 - d3) + (d5 - d6))))
        denom = 1.0 / (va + vb + vc)
        return add(a, add(mul(ab, vb * denom), mul(ac, vc * denom)))

    def closest(self, p):
        best, best_d = None, math.inf
        stack = [0] if self.nodes else []
        while stack:
            lo, hi, start, end, left, right = self.nodes[stack.pop()]
            dx = max(lo[0] - p[0], 0, p[0] - hi[0])
            dy = max(lo[1] - p[1], 0, p[1] - hi[1])
            dz = max(lo[2] - p[2], 0, p[2] - hi[2])
            if dx * dx + dy * dy + dz * dz >= best_d:
                continue
            if left < 0:
                for k in range(start, end):
                    q = self.closest_on_tri(p, *(self.verts[j] for j in self.tris[self.order[k]]))
                    dd = dot(sub(p, q), sub(p, q))
                    if dd < best_d:
                        best, best_d = q, dd
            else:
                stack += [left, right]
        return best

    def inside(self, p):
        """Majority parity vote along three skewed directions (robust for closed meshes)."""
        votes = 0
        for d in ((0.0123, 0.0217, 1.0), (1.0, 0.0331, 0.0147), (0.0271, 1.0, 0.0113)):
            d = norm(d)
            count, t = 0, 0.0
            o = p
            while True:
                r = self.intersect(o, d, math.inf)
                if not r:
                    break
                count += 1
                o = add(o, mul(d, r[0] + 1e-7))
                if count > 512:
                    break
            votes += count & 1
        return votes >= 2

    def sdf(self, p):
        q = self.closest(p)
        d = length(sub(p, q))
        return -d if self.inside(p) else d

    def samples(self):
        step = max(1, len(self.verts) // 6000)
        return self.verts[::step]


# ------------------------------------------------------------------ mesh files

def load_obj(lines):
    verts, tris = [], []
    for line in lines:
        if line.startswith("v "):
            verts.append(tuple(float(x) for x in line.split()[1:4]))
        elif line.startswith("f "):
            idx = []
            for tok in line.split()[1:]:
                i = int(tok.split("/")[0])
                idx.append(i - 1 if i > 0 else len(verts) + i)
            for k in range(1, len(idx) - 1):
                tris.append((idx[0], idx[k], idx[k + 1]))
    return verts, tris


def quat_mat(q):
    x, y, z, w = q
    return ((1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (x * z - y * w)),
            (2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w)),
            (2 * (x * z + y * w), 2 * (y * z - x * w), 1 - 2 * (x * x + y * y)))


def mat4_mul(a, b):
    return [[sum(a[k][r] * b[c][k] for k in range(4)) for r in range(4)] for c in range(4)]


def part_matches(name, part):
    """The renderer's `file.glb#PART` rule (runtime/hwrt_mesh.h, mesh_select_part)."""
    invert = part.startswith("!")
    needle = (part[1:] if invert else part).lower()
    anchored = needle.startswith("*")
    needle = needle[1:] if anchored else needle
    if not needle:
        raise ValueError("empty mesh part after '#'")
    hit = isinstance(name, str) and (name.lower().endswith(needle) if anchored else needle in name.lower())
    return hit != invert


def load_glb(path, part=None):
    data = Path(path).read_bytes()
    magic, _, total = struct.unpack_from("<III", data, 0)
    if magic != 0x46546C67:
        raise ValueError(f"not a GLB file: {path}")
    offset, doc, binary = 12, None, b""
    while offset < total:
        size, kind = struct.unpack_from("<II", data, offset)
        chunk = data[offset + 8: offset + 8 + size]
        if kind == 0x4E4F534A:
            doc = json.loads(chunk)
        elif kind == 0x004E4942:
            binary = chunk
        offset += 8 + size
    views, accessors = doc.get("bufferViews", []), doc.get("accessors", [])
    comps = {5126: ("f", 4), 5125: ("I", 4), 5123: ("H", 2), 5121: ("B", 1)}
    widths = {"SCALAR": 1, "VEC3": 3}

    def read(index):
        acc = accessors[index]
        view = views[acc["bufferView"]]
        fmt, size = comps[acc["componentType"]]
        n = widths[acc["type"]]
        stride = view.get("byteStride") or size * n
        base = view.get("byteOffset", 0) + acc.get("byteOffset", 0)
        return [struct.unpack_from("<" + fmt * n, binary, base + i * stride) for i in range(acc["count"])]

    verts, tris = [], []
    ident = [[1.0 if r == c else 0.0 for r in range(4)] for c in range(4)]

    def local(node):
        if "matrix" in node:
            m = node["matrix"]
            return [m[c * 4:c * 4 + 4] for c in range(4)]
        r = quat_mat(node.get("rotation", (0, 0, 0, 1)))
        s = node.get("scale", (1, 1, 1))
        t = node.get("translation", (0, 0, 0))
        return [[*(r[c][k] * s[c] for k in range(3)), 0.0] for c in range(3)] + [[*t, 1.0]]

    def visit(i, parent):
        node = doc["nodes"][i]
        m = mat4_mul(parent, local(node))
        if "mesh" in node:
            for prim in doc["meshes"][node["mesh"]].get("primitives", []):
                if prim.get("mode", 4) != 4:
                    continue
                if part is not None:
                    mats = doc.get("materials", [])
                    mi = prim.get("material")
                    name = mats[mi].get("name") if isinstance(mi, int) and mi < len(mats) else None
                    if not part_matches(name, part):
                        continue
                pos = read(prim["attributes"]["POSITION"])
                base = len(verts)
                for p in pos:
                    w = tuple(m[0][k] * p[0] + m[1][k] * p[1] + m[2][k] * p[2] + m[3][k] for k in range(3))
                    verts.append((w[0], -w[2], w[1]))  # glTF +Y up -> CleverFX +Z up
                idx = [i[0] for i in read(prim["indices"])] if "indices" in prim else list(range(len(pos)))
                tris.extend((base + idx[k], base + idx[k + 1], base + idx[k + 2]) for k in range(0, len(idx) - 2, 3))
        for child in node.get("children", []):
            visit(child, m)

    scenes = doc.get("scenes") or [{"nodes": list(range(len(doc.get("nodes", []))))}]
    for root in scenes[doc.get("scene", 0)].get("nodes", []):
        visit(root, ident)
    return verts, tris


# ------------------------------------------------------------------ scene

class Object:
    def __init__(self, index, kind, ordinal, line, mat, name, build, flags):
        self.index, self.kind, self.ordinal, self.line = index, kind, ordinal, line
        self.mat, self.name, self.build, self.flags = mat, name, build, flags
        self.take = None
        self._shape = None

    @property
    def shape(self):
        if self._shape is None:
            self._shape = self.build()
        return self._shape

    def describe(self):
        out = {"index": self.index, "id": f"{self.kind}#{self.ordinal}", "line": self.line, "kind": self.kind}
        if self.mat:
            out["mat"] = self.mat
        if self.name:
            out["name"] = self.name
        if self.take is not None:
            out["take"] = self.take
        return out


class Camera:
    def __init__(self, pos, target, lens=50.0, shift=(0.0, 0.0), roll=0.0, w=1920, h=1080):
        self.pos, self.target, self.lens = tuple(pos), tuple(target), float(lens)
        self.shift, self.roll, self.w, self.h = tuple(shift), float(roll), int(w), int(h)
        fwd = norm(sub(self.target, self.pos))
        right = cross(fwd, (0.0, 0.0, 1.0))
        right = norm(right) if length(right) > 0 else (1.0, 0.0, 0.0)
        up = cross(right, fwd)
        if self.roll:
            c, s = math.cos(self.roll), math.sin(self.roll)
            right, up = sub(mul(right, c), mul(up, s)), add(mul(up, c), mul(right, s))
        self.fwd, self.right, self.up = fwd, right, up
        self.tx = 18.0 / self.lens
        self.ty = self.tx * self.h / self.w

    def project(self, p):
        """Pixel coordinates (x right, y down) or None when behind the camera."""
        rel = sub(p, self.pos)
        z = dot(rel, self.fwd)
        if z <= 1e-6:
            return None
        ndx = dot(rel, self.right) / (z * self.tx) - self.shift[0]
        ndy = dot(rel, self.up) / (z * self.ty) - self.shift[1]
        return (ndx + 1) * 0.5 * self.w, (1 - ndy) * 0.5 * self.h

    def view(self):
        return {"pos": rnd(list(self.pos)), "target": rnd(list(self.target)), "lens": rnd(self.lens)}


class Scene:
    def __init__(self, ir, asset_root):
        self.plugin_records = plugin_records(ir)
        ir, assets = split_assets(ir)
        self.objects, self.camera = [], {"pos": (0.0, -5.0, 1.0), "target": (0.0, 0.0, 1.0), "lens": 50.0}
        counts, takes = {}, {}
        for line, text in enumerate(ir.splitlines(), 1):
            tokens = shlex.split(text, comments=True)
            if tokens and tokens[0] == "take":
                opts = dict(zip(tokens[1::2], tokens[2::2]))
                for prim in opts.get("prims", opts.get("prim", "")).split(","):
                    if prim:
                        takes[int(prim)] = opts.get("path", "")
                continue
            if not tokens or tokens[0] not in ALLOWED:
                continue
            kind, args = tokens[0], tokens[1:]
            if kind == "material":
                continue
            f = fields(kind, args)
            if kind == "camera":
                self.camera = {"pos": f["pos"], "target": f["target"], "lens": f.get("lens", 50.0),
                               "shift": f.get("shift", (0.0, 0.0)), "roll": f.get("roll", 0.0)}
                continue
            if kind not in PRIMITIVES:
                continue
            name = None
            if "#" in text:
                comment = text.split("#", 1)[1].strip()
                if comment.startswith("name:"):
                    name = comment[5:].strip()
            ordinal = counts.get(kind, 0)
            counts[kind] = ordinal + 1
            shape = (lambda kind=kind, f=f: Scene.shape(kind, f, assets, asset_root))
            flags = [k for k in ("light", "nocam", "noshadow") if f.get(k)]
            if kind == "arealight":
                flags = ["light", "nocam"]
            self.objects.append(Object(len(self.objects), kind, ordinal, line, f.get("mat"), name, shape, flags))
        # A take(...) template only lends its material to the .cfxtake bodies and is never traced.
        for prim, path in takes.items():
            if prim < len(self.objects):
                obj = self.objects[prim]
                obj.take = path
                obj.flags = sorted(set(obj.flags) | {"nocam", "noshadow"})
                obj.build = (lambda path=path: (_ for _ in ()).throw(ValueError(
                    f"take template: its bodies are animated from {path}; geometry queries do not cover take bodies")))

    @staticmethod
    def shape(kind, f, assets, asset_root):
        if kind == "sphere":
            return Sphere(f["c"], f["r"])
        if kind == "box":
            if "lo" in f:
                return Box(mul(add(f["lo"], f["hi"]), 0.5), mul(sub(f["hi"], f["lo"]), 0.5))
            return Box(f["c"], mul(f["size"], 0.5))
        if kind == "rbox":
            half = f["half"] if "half" in f else mul(f["size"], 0.5)
            return Box(f["c"], half, f["r"], f.get("flip", False))
        if kind == "cyl":
            return Cylinder(f["a"], f["b"], f["r"])
        if kind == "torus":
            return Torus(f["c"], {"x": 0, "y": 1}.get(f.get("axis"), 2), f["major"], f["minor"])
        if kind == "rect":
            return Rect(f["c"], f["u"], f["v"])
        if kind == "arealight":
            loc, target = f["loc"], f["target"]
            z = norm(sub(loc, target))
            x = norm(cross((0.0, 0.0, 1.0), z))
            y = cross(z, x)
            sx, sy = f["size"]
            return Rect(loc, mul(x, sx * 0.5), mul(y, sy * 0.5))
        # mesh
        path = f["path"]
        if path.startswith("@cleverfx-obj/"):
            key = path.split("/", 1)[1].rsplit(".", 1)[0]
            verts, tris = load_obj(assets[key])
        else:
            path, _, part = path.partition("#") if "#" in path else (path, "", None)
            file = Path(path) if Path(path).is_absolute() else Path(asset_root) / path
            if part is not None and file.suffix.lower() != ".glb":
                raise ValueError("a '#part' selector needs a .glb with named materials")
            verts, tris = load_glb(file, part) if file.suffix.lower() == ".glb" else load_obj(
                file.read_text(encoding="utf-8").splitlines())
        rot = rotation(f.get("rot", (0.0, 0.0, 0.0)))
        scale, pos = f.get("scale", (1.0, 1.0, 1.0)), f.get("pos", (0.0, 0.0, 0.0))
        world = [add(matvec(rot, (v[0] * scale[0], v[1] * scale[1], v[2] * scale[2])), pos) for v in verts]
        return Mesh(world, tris)

    def make_camera(self, view=None, w=1920, h=1080):
        cam = dict(self.camera)
        if view:
            cam.update({k: v for k, v in view.items() if k in ("pos", "target", "lens", "shift", "roll")})
        return Camera(cam["pos"], cam["target"], cam.get("lens", 50.0), cam.get("shift", (0.0, 0.0)),
                      cam.get("roll", 0.0), w, h)

    def select(self, selector):
        sel = str(selector).strip()
        if sel == "all":
            return [o for o in self.objects if o.take is None]
        if sel.lstrip("#").isdigit():
            i = int(sel.lstrip("#"))
            if i < len(self.objects):
                return [self.objects[i]]
        elif sel.startswith("line:") and sel[5:].isdigit():
            found = [o for o in self.objects if o.line == int(sel[5:])]
            if found:
                return found
        elif "#" in sel:
            kind, _, n = sel.partition("#")
            found = [o for o in self.objects if o.kind == kind and str(o.ordinal) == n]
            if found:
                return found
        else:
            found = [o for o in self.objects if o.name == sel] or [o for o in self.objects if o.mat == sel]
            if found:
                return found
        raise ValueError(f"no object matches {selector!r}; use an index, kind#n, line:N, a name, a material or all")


# ------------------------------------------------------------------ queries

def union_aabb(objs):
    if not objs:
        raise ValueError("no objects selected for bounds")
    boxes = [o.shape.aabb() for o in objs]
    return (tuple(min(b[0][i] for b in boxes) for i in range(3)), tuple(max(b[1][i] for b in boxes) for i in range(3)))


def q_bounds(scene, args):
    objs = scene.select(args["object"])
    lo, hi = union_aabb(objs)
    return {"objects": [o.describe() for o in objs], "min": rnd(list(lo)), "max": rnd(list(hi)),
            "center": rnd(list(mul(add(lo, hi), 0.5))), "size": rnd(list(sub(hi, lo)))}


def screen_of(objs, cam):
    pts = [p for o in objs for p in o.shape.samples()]
    proj = [cam.project(p) for p in pts]
    front = [q for q in proj if q is not None]
    if not front:
        return {"visible": False, "behind_camera": True, "inside_fraction": 0.0, "coverage_pct": 0.0}
    x0, x1 = min(q[0] for q in front), max(q[0] for q in front)
    y0, y1 = min(q[1] for q in front), max(q[1] for q in front)
    cx0, cx1 = max(0.0, min(cam.w, x0)), max(0.0, min(cam.w, x1))
    cy0, cy1 = max(0.0, min(cam.h, y0)), max(0.0, min(cam.h, y1))
    full = max((x1 - x0) * (y1 - y0), 1e-12)
    clipped = (cx1 - cx0) * (cy1 - cy0)
    in_front = len(front) / len(proj)
    inside = sum(0 <= q[0] <= cam.w and 0 <= q[1] <= cam.h for q in front) / len(proj)
    return {
        "visible": clipped > 0,
        "bbox_px": rnd([x0, y0, x1, y1], 1),
        "bbox_clipped_px": rnd([cx0, cy0, cx1, cy1], 1),
        "coverage_pct": rnd(100.0 * clipped / (cam.w * cam.h), 3),
        "fill": rnd(max((cx1 - cx0) / cam.w, (cy1 - cy0) / cam.h), 4) if clipped > 0 else 0.0,
        "inside_fraction": rnd(inside, 4),
        "bbox_inside_fraction": rnd(min(1.0, clipped / full), 4) if in_front == 1.0 else None,
        "behind_camera": in_front < 1.0,
        "cropped": inside < 0.999,
    }


def q_screen(scene, args, cam):
    objs = scene.select(args["object"])
    out = screen_of(objs, cam)
    out["objects"] = [o.describe() for o in objs]
    out["image"] = [cam.w, cam.h]
    return out


def vec_arg(value):
    if isinstance(value, str):
        value = [float(x) for x in value.replace(",", " ").split()]
    v = tuple(float(x) for x in value)
    if len(v) != 3 or not all(math.isfinite(x) for x in v):
        raise ValueError("expected three finite numbers")
    return v


def q_ray(scene, args):
    o, d = vec_arg(args["origin"]), norm(vec_arg(args["dir"]))
    if d == (0.0, 0.0, 0.0):
        raise ValueError("ray direction must be nonzero")
    best = None
    for obj in scene.objects:
        if "nocam" in obj.flags and not args.get("include_hidden"):
            continue
        hit = obj.shape.intersect(o, d, best[0] if best else math.inf)
        if hit and hit[0] >= 0 and (best is None or hit[0] < best[0]):
            best = (hit[0], hit[1], obj)
    if not best:
        return {"hit": False}
    t, n, obj = best
    return {"hit": True, "object": obj.describe(), "distance": rnd(t, 6), "point": rnd(list(add(o, mul(d, t))), 6),
            "normal": rnd(list(n), 5)}


def q_contact(scene, args):
    a_objs, b_objs = scene.select(args["a"]), scene.select(args["b"])
    if len(a_objs) != 1 or len(b_objs) != 1:
        raise ValueError("contact needs exactly one object on each side")
    a, b = a_objs[0].shape, b_objs[0].shape
    best = None  # (signed distance, point on source, source shape, other shape)
    for src, other in ((a, b), (b, a)):
        for p in src.samples():
            d = other.sdf(p)
            if best is None or d < best[0]:
                best = (d, p, src, other)
    d, p, src, other = best
    if d > 0:
        # Alternate projections between the two surfaces to converge on the closest pair.
        for _ in range(24):
            q = other.closest(p)
            p2 = src.closest(q)
            if length(sub(p2, p)) < 1e-10:
                break
            p = p2
        q = other.closest(p)
        d = min(d, length(sub(p, q)))
    else:
        q = other.closest(p)
    status = "touching" if abs(d) <= CONTACT_TOL else ("floating" if d > 0 else "penetrating")
    point_a, point_b = (p, q) if src is a else (q, p)
    return {"a": a_objs[0].describe(), "b": b_objs[0].describe(), "gap_m": rnd(d, 6),
            "penetration_m": rnd(max(0.0, -d), 6), "status": status,
            "point_a": rnd(list(point_a), 5), "point_b": rnd(list(point_b), 5),
            "tolerance_m": CONTACT_TOL, "signed": not (isinstance(a, Rect) or isinstance(b, Rect))}


def q_auto_frame(scene, args, cam):
    objs = scene.select(args["object"])
    fill = float(args.get("fill", 0.6))
    if not 0.02 <= fill <= 1.0:
        raise ValueError("fill must be between 0.02 and 1")
    lo, hi = union_aabb(objs)
    center = mul(add(lo, hi), 0.5)
    radius = 0.5 * length(sub(hi, lo))
    direction = cam.fwd
    pts = [p for o in objs for p in o.shape.samples()]

    def measure(dist):
        trial = Camera(sub(center, mul(direction, dist)), center, cam.lens, cam.shift, cam.roll, cam.w, cam.h)
        proj = [trial.project(p) for p in pts]
        if any(q is None for q in proj):
            return math.inf, trial
        xs, ys = [q[0] for q in proj], [q[1] for q in proj]
        spread = max((max(xs) - min(xs)) / cam.w, (max(ys) - min(ys)) / cam.h)
        # keep the box centered: the larger half-extent from frame center decides the fill
        off = max(max(abs(x - cam.w / 2) for x in xs) * 2 / cam.w, max(abs(y - cam.h / 2) for y in ys) * 2 / cam.h)
        return max(spread, off), trial

    near, far = radius * 1e-3 + 0.05, max(radius, 0.1) * 4000.0
    for _ in range(80):
        mid = math.sqrt(near * far)
        if measure(mid)[0] > fill:
            near = mid
        else:
            far = mid
    dist = far
    achieved, trial = measure(dist)
    pos = trial.pos
    return {"objects": [o.describe() for o in objs], "fill_target": fill, "fill": rnd(achieved, 4),
            "distance": rnd(dist, 5), "view": trial.view(),
            "screen": screen_of(objs, trial),
            "clvr": "camera(Cam(pos = v3({:.4f}f32, {:.4f}f32, {:.4f}f32), target = v3({:.4f}f32, {:.4f}f32, "
                    "{:.4f}f32), lens = {:.2f}f32))".format(*pos, *center, cam.lens)}


def run_query(scene, query, cam):
    op = query.get("op")
    if op == "objects":
        return {"objects": [o.describe() for o in scene.objects], "camera": cam.view(), "image": [cam.w, cam.h]}
    if op == "bounds":
        return q_bounds(scene, query)
    if op == "screen":
        return q_screen(scene, query, cam)
    if op == "ray":
        return q_ray(scene, query)
    if op == "contact":
        return q_contact(scene, query)
    if op == "auto_frame":
        return q_auto_frame(scene, query, cam)
    if op == "plugin":
        return answer_query(scene.plugin_records, query.get("name"))
    raise ValueError(f"unknown query {op!r}")


def parse_cli_query(text):
    words = shlex.split(text)
    if not words:
        raise ValueError("empty query")
    op, rest = words[0], words[1:]
    shapes = {"objects": [], "bounds": ["object"], "screen": ["object"], "ray": ["origin", "dir"],
              "contact": ["a", "b"], "auto_frame": ["object", "fill"], "plugin": ["name"]}
    if op not in shapes:
        raise ValueError(f"unknown query {op!r}; expected one of {', '.join(shapes)}")
    keys = shapes[op]
    if op == "plugin" and len(rest) > 1:
        rest = [" ".join(rest)]  # a baked query with arguments: plugin wave.height 5 5
    if len(rest) > len(keys) or len(rest) < len(keys) - (op in ("auto_frame", "plugin")):
        raise ValueError(f"usage: {op} {' '.join('<' + k + '>' for k in keys)}")
    return {"op": op, **dict(zip(keys, rest))}


def ask(scene_path, queries, view=None, w=1920, h=1080):
    """Load a scene once and answer a batch of queries."""
    ir, _ = read_scene(scene_path)
    scene = Scene(ir, asset_directory(scene_path))
    cam = scene.make_camera(view, w, h)
    answers = []
    for q in queries:
        try:
            answers.append({"query": q, "ok": True, **run_query(scene, q, cam)})
        except (KeyError, ValueError, TypeError, OSError) as error:
            answers.append({"query": q, "ok": False, "error": str(error) if not isinstance(error, KeyError)
                            else f"missing argument {error.args[0]!r}"})
    return answers


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("scene", type=Path)
    parser.add_argument("queries", nargs="*", help='queries such as "bounds mesh#0" "screen 3"')
    parser.add_argument("--batch", help="JSON array of query objects, a file path or - for stdin")
    parser.add_argument("--view", help='camera override JSON: {"pos":[..],"target":[..],"lens":..}')
    parser.add_argument("--w", type=int, default=1920)
    parser.add_argument("--h", type=int, default=1080)
    args = parser.parse_args()
    try:
        queries = [parse_cli_query(q) for q in args.queries]
        if args.batch:
            raw = sys.stdin.read() if args.batch == "-" else (
                Path(args.batch).read_text() if Path(args.batch).is_file() else args.batch)
            batch = json.loads(raw)
            queries += batch if isinstance(batch, list) else [batch]
        if not queries:
            queries = [{"op": "objects"}]
        view = json.loads(args.view) if args.view else None
        answers = ask(args.scene, queries, view, args.w, args.h)
    except (OSError, ValueError) as error:
        print(f"cleverfx ask: {error}", file=sys.stderr)
        return 2
    print(json.dumps(answers if len(answers) != 1 else answers[0], separators=(",", ":")))
    return int(not all(a["ok"] for a in answers))


if __name__ == "__main__":
    sys.exit(main())
